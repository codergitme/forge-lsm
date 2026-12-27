#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "forge/db.h"
#include "forge/iterator.h"
#include "forge/options.h"
#include "forge/status.h"
#include "forge/write_batch.h"

namespace {

void Check(const forge::Status& s, std::string_view context) {
  if (!s.ok()) {
    std::cerr << "[FAIL] " << context << ": " << s.ToString() << "\n";
    std::exit(1);
  }
}

struct Aggregation {
  size_t count = 0;
  double min_val = std::numeric_limits<double>::infinity();
  double max_val = -std::numeric_limits<double>::infinity();
  double sum = 0.0;

  void Add(double v) {
    ++count;
    min_val = std::min(min_val, v);
    max_val = std::max(max_val, v);
    sum += v;
  }

  double Avg() const { return count > 0 ? sum / static_cast<double>(count) : 0.0; }
};

/// Encodes a composite lexicographical key: "<sensor_id>|<20-digit zero-padded ts>".
std::string MakeKey(std::string_view sensor_id, uint64_t timestamp_sec) {
  std::ostringstream oss;
  oss << sensor_id << '|' << std::setw(20) << std::setfill('0') << timestamp_sec;
  return oss.str();
}

/// Queries and aggregates all readings for `sensor_id` in [start_ts, end_ts).
Aggregation QueryRange(forge::DB* db, std::string_view sensor_id, uint64_t start_ts,
                       uint64_t end_ts) {
  const std::string start_key = MakeKey(sensor_id, start_ts);
  const std::string end_key = MakeKey(sensor_id, end_ts);

  Aggregation agg;
  forge::ReadOptions ro;
  ro.fill_cache = false;
  std::unique_ptr<forge::Iterator> it(db->NewIterator(ro));

  for (it->Seek(start_key); it->Valid() && it->key() < end_key; it->Next()) {
    std::string val_str(it->value());
    double reading = std::stod(val_str);
    agg.Add(reading);
  }
  Check(it->status(), "time-range query");
  return agg;
}

}  // namespace

int main() {
  const std::string db_path =
      (std::filesystem::temp_directory_path() / "forge_example_mini_timeseries").string();

  forge::Options opts;
  opts.create_if_missing = true;
  opts.write_buffer_size = 512 * 1024;  // Encourage flushes during ingestion.
  forge::DestroyDB(db_path, opts);

  std::unique_ptr<forge::DB> db;
  Check(forge::DB::Open(opts, db_path, &db), "DB::Open");

  std::cout << "=== forge-lsm Mini Time-Series Engine Example ===\n";

  const std::vector<std::string> sensors = {"temp-rack-01", "temp-rack-02", "humidity-01",
                                            "power-pdu-01"};
  constexpr uint64_t kBaseTs = 1700000000ULL;
  constexpr size_t kReadingsPerSensor = 1000;
  constexpr size_t kBatchSize = 200;

  // Ingest 4,000 sensor readings in atomic WriteBatches.
  forge::WriteOptions wo;
  forge::WriteBatch batch;
  size_t total_ingested = 0;

  for (size_t t = 0; t < kReadingsPerSensor; ++t) {
    uint64_t ts = kBaseTs + t;
    for (size_t s_idx = 0; s_idx < sensors.size(); ++s_idx) {
      double value = 20.0 + static_cast<double>(s_idx) * 15.0 +
                     static_cast<double>((t * 17 + s_idx * 31) % 100) * 0.1;
      std::ostringstream val_ss;
      val_ss << std::fixed << std::setprecision(2) << value;
      batch.Put(MakeKey(sensors[s_idx], ts), val_ss.str());
      ++total_ingested;

      if (batch.Count() >= kBatchSize) {
        Check(db->Write(wo, &batch), "WriteBatch ingest");
        batch.Clear();
      }
    }
  }
  if (batch.Count() > 0) {
    Check(db->Write(wo, &batch), "WriteBatch ingest (final)");
  }
  std::cout << "Ingested " << total_ingested << " readings across " << sensors.size()
            << " sensors.\n";

  // Query time window [kBaseTs + 200, kBaseTs + 500) per sensor.
  const uint64_t q_start = kBaseTs + 200;
  const uint64_t q_end = kBaseTs + 500;
  std::cout << "\n--- Aggregations for window [" << q_start << ", " << q_end << ") ---\n";
  std::cout << std::left << std::setw(16) << "Sensor" << std::right << std::setw(8) << "Count"
            << std::setw(10) << "Min" << std::setw(10) << "Max" << std::setw(10) << "Avg"
            << "\n";

  for (const auto& sensor : sensors) {
    Aggregation agg = QueryRange(db.get(), sensor, q_start, q_end);
    std::cout << std::left << std::setw(16) << sensor << std::right << std::setw(8) << agg.count
              << std::fixed << std::setprecision(2) << std::setw(10) << agg.min_val
              << std::setw(10) << agg.max_val << std::setw(10) << agg.Avg() << "\n";
  }

  // Flush and compact the keyspace, then print stats.
  Check(db->Flush(), "Flush");
  db->CompactRange(nullptr, nullptr);
  std::cout << "\nFlushed and compacted time-series SSTables.\n";

  std::string stats;
  if (db->GetProperty("forge.stats", &stats)) {
    std::cout << "\n--- DB Stats ---\n" << stats;
    if (stats.empty() || stats.back() != '\n') {
      std::cout << "\n";
    }
  }

  db.reset();
  forge::DestroyDB(db_path, opts);
  std::cout << "\nDone.\n";
  return 0;
}
