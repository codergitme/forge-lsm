#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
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

constexpr std::string_view kDefaultDbPath = "./forge_data";

struct CliConfig {
  std::string db_path = std::string(kDefaultDbPath);
  bool sync_writes = false;
  bool verify_checksums = false;
  bool create_if_missing = true;
  std::vector<std::string> args;
};

void PrintUsage(std::ostream& os, std::string_view prog) {
  os << "forge_cli - interactive and one-shot CLI for forge-lsm\n\n"
     << "Usage:\n"
     << "  " << prog << " [options] [<command> [args...]]\n\n"
     << "Options:\n"
     << "  --db <path>            Database directory (default: " << kDefaultDbPath << ")\n"
     << "  --sync                 Use fsync() for write operations\n"
     << "  --verify-checksums     Verify block CRC32C checksums on reads\n"
     << "  -h, --help             Show this help message\n\n"
     << "Commands:\n"
     << "  put <key> <value>              Insert or overwrite a key-value pair\n"
     << "  get <key>                      Fetch the value for a key\n"
     << "  del <key>                      Delete a key\n"
     << "  exists <key>                   Check whether a key exists\n"
     << "  scan [start] [end] [--limit N] Scan keys in [start, end) (optional limit)\n"
     << "  batch <k1=v1> [k2=v2 ...]      Atomically put multiple key-value pairs\n"
     << "  compact                        Compact the entire key range\n"
     << "  flush                          Flush active memtable to L0 SSTable\n"
     << "  stats                          Print LSM properties and level statistics\n"
     << "  bench [count]                  Run write/read/scan throughput benchmark\n"
     << "  destroy                        Destroy the database directory on disk\n"
     << "  help                           Show command help\n"
     << "  quit / exit                    Exit interactive REPL mode\n\n"
     << "If no command is provided, forge_cli starts in interactive REPL mode.\n";
}

void PrintCommandHelp(std::ostream& os) {
  os << "Commands:\n"
     << "  put <key> <value>              Insert or overwrite a key-value pair\n"
     << "  get <key>                      Fetch the value for a key\n"
     << "  del <key>                      Delete a key\n"
     << "  exists <key>                   Check whether a key exists\n"
     << "  scan [start] [end] [--limit N] Scan keys in [start, end) (optional limit)\n"
     << "  batch <k1=v1> [k2=v2 ...]      Atomically put multiple key-value pairs\n"
     << "  compact                        Compact the entire key range\n"
     << "  flush                          Flush active memtable to L0 SSTable\n"
     << "  stats                          Print LSM properties and level statistics\n"
     << "  bench [count]                  Run write/read/scan throughput benchmark\n"
     << "  destroy                        Destroy the database directory on disk\n"
     << "  help                           Show this help message\n"
     << "  quit / exit                    Exit REPL\n";
}

bool ParseSizeT(const std::string& text, size_t* out) {
  if (text.empty() || text[0] == '-') {
    return false;
  }
  char* end = nullptr;
  errno = 0;
  unsigned long long val = std::strtoull(text.c_str(), &end, 10);
  if (errno != 0 || end != text.c_str() + text.size()) {
    return false;
  }
  *out = static_cast<size_t>(val);
  return true;
}

std::vector<std::string> TokenizeLine(const std::string& line) {
  std::vector<std::string> tokens;
  std::string current;
  bool in_token = false;
  char quote = '\0';

  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (quote != '\0') {
      if (c == '\\' && i + 1 < line.size()) {
        char next = line[++i];
        switch (next) {
          case 'n':
            current.push_back('\n');
            break;
          case 't':
            current.push_back('\t');
            break;
          case 'r':
            current.push_back('\r');
            break;
          default:
            current.push_back(next);
            break;
        }
      } else if (c == quote) {
        quote = '\0';
      } else {
        current.push_back(c);
      }
      continue;
    }

    if (c == '"' || c == '\'') {
      quote = c;
      in_token = true;
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (in_token) {
        tokens.push_back(std::move(current));
        current.clear();
        in_token = false;
      }
    } else if (c == '#' && !in_token) {
      break;
    } else {
      current.push_back(c);
      in_token = true;
    }
  }

  if (in_token) {
    tokens.push_back(std::move(current));
  }
  return tokens;
}

forge::Options MakeOptions(const CliConfig& cfg) {
  forge::Options opts;
  opts.create_if_missing = cfg.create_if_missing;
  return opts;
}

forge::Status OpenDb(const CliConfig& cfg, std::unique_ptr<forge::DB>* db) {
  return forge::DB::Open(MakeOptions(cfg), cfg.db_path, db);
}

int CmdPut(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  if (args.size() != 3) {
    std::cerr << "Usage: put <key> <value>\n";
    return 1;
  }
  forge::WriteOptions wo;
  wo.sync = cfg.sync_writes;
  forge::Status s = db->Put(wo, args[1], args[2]);
  if (!s.ok()) {
    std::cerr << "Error: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "OK\n";
  return 0;
}

int CmdGet(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  if (args.size() != 2) {
    std::cerr << "Usage: get <key>\n";
    return 1;
  }
  forge::ReadOptions ro;
  ro.verify_checksums = cfg.verify_checksums;
  std::string value;
  forge::Status s = db->Get(ro, args[1], &value);
  if (s.IsNotFound()) {
    std::cerr << "(not found)\n";
    return 1;
  }
  if (!s.ok()) {
    std::cerr << "Error: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << value << "\n";
  return 0;
}

int CmdDel(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  if (args.size() != 2) {
    std::cerr << "Usage: del <key>\n";
    return 1;
  }
  forge::WriteOptions wo;
  wo.sync = cfg.sync_writes;
  forge::Status s = db->Delete(wo, args[1]);
  if (!s.ok()) {
    std::cerr << "Error: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "OK\n";
  return 0;
}

int CmdExists(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  if (args.size() != 2) {
    std::cerr << "Usage: exists <key>\n";
    return 1;
  }
  forge::ReadOptions ro;
  ro.verify_checksums = cfg.verify_checksums;
  std::string value;
  forge::Status s = db->Get(ro, args[1], &value);
  if (s.ok()) {
    std::cout << "true\n";
    return 0;
  }
  if (s.IsNotFound()) {
    std::cout << "false\n";
    return 1;
  }
  std::cerr << "Error: " << s.ToString() << "\n";
  return 1;
}

int CmdScan(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  std::string start_key;
  std::string end_key;
  bool has_start = false;
  bool has_end = false;
  size_t limit = 0;
  bool has_limit = false;

  std::vector<std::string> positional;
  for (size_t i = 1; i < args.size(); ++i) {
    if (args[i] == "--limit") {
      if (i + 1 >= args.size() || !ParseSizeT(args[i + 1], &limit)) {
        std::cerr << "Error: --limit requires a non-negative integer\n";
        return 1;
      }
      has_limit = true;
      ++i;
    } else if (args[i].rfind("--limit=", 0) == 0) {
      if (!ParseSizeT(args[i].substr(8), &limit)) {
        std::cerr << "Error: --limit requires a non-negative integer\n";
        return 1;
      }
      has_limit = true;
    } else {
      positional.push_back(args[i]);
    }
  }

  if (positional.size() > 2) {
    std::cerr << "Usage: scan [start] [end] [--limit N]\n";
    return 1;
  }
  if (positional.size() >= 1) {
    start_key = positional[0];
    has_start = true;
  }
  if (positional.size() == 2) {
    end_key = positional[1];
    has_end = true;
  }

  forge::ReadOptions ro;
  ro.verify_checksums = cfg.verify_checksums;
  ro.fill_cache = false;

  std::unique_ptr<forge::Iterator> it(db->NewIterator(ro));
  if (!it) {
    std::cerr << "Error: failed to create iterator\n";
    return 1;
  }

  if (has_start) {
    it->Seek(start_key);
  } else {
    it->SeekToFirst();
  }

  size_t count = 0;
  for (; it->Valid(); it->Next()) {
    if (has_limit && count >= limit) {
      break;
    }
    std::string_view k = it->key();
    if (has_end && k >= end_key) {
      break;
    }
    std::cout << k << " => " << it->value() << "\n";
    ++count;
  }

  forge::Status s = it->status();
  if (!s.ok()) {
    std::cerr << "Error during scan: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "(" << count << (count == 1 ? " entry" : " entries") << ")\n";
  return 0;
}

int CmdBatch(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  if (args.size() < 2) {
    std::cerr << "Usage: batch <k1=v1> [k2=v2 ...]\n";
    return 1;
  }

  forge::WriteBatch batch;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string& pair = args[i];
    size_t eq = pair.find('=');
    if (eq == std::string::npos || eq == 0) {
      std::cerr << "Error: invalid batch entry '" << pair << "' (expected key=value)\n";
      return 1;
    }
    std::string_view k(pair.data(), eq);
    std::string_view v(pair.data() + eq + 1, pair.size() - eq - 1);
    batch.Put(k, v);
  }

  forge::WriteOptions wo;
  wo.sync = cfg.sync_writes;
  forge::Status s = db->Write(wo, &batch);
  if (!s.ok()) {
    std::cerr << "Error: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "OK (" << batch.Count() << " operations committed)\n";
  return 0;
}

int CmdCompact(forge::DB* db) {
  auto t0 = std::chrono::steady_clock::now();
  db->CompactRange(nullptr, nullptr);
  auto t1 = std::chrono::steady_clock::now();
  double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  std::cout << "OK (compacted in " << std::fixed << std::setprecision(2) << ms << " ms)\n";
  return 0;
}

int CmdFlush(forge::DB* db) {
  forge::Status s = db->Flush();
  if (!s.ok()) {
    std::cerr << "Error: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "OK\n";
  return 0;
}

int CmdStats(forge::DB* db, const CliConfig& cfg) {
  std::cout << "Database: " << cfg.db_path << "\n";

  std::string val;
  if (db->GetProperty("forge.stats", &val)) {
    std::cout << "\n[forge.stats]\n" << val;
    if (val.empty() || val.back() != '\n') {
      std::cout << "\n";
    }
  }

  if (db->GetProperty("forge.approximate-memory-usage", &val)) {
    std::cout << "Approximate memory usage: " << val << " bytes\n";
  }

  bool printed_level_header = false;
  for (int level = 0; level < 7; ++level) {
    std::string prop = "forge.num-files-at-level" + std::to_string(level);
    if (db->GetProperty(prop, &val)) {
      if (!printed_level_header) {
        std::cout << "\n[files per level]\n";
        printed_level_header = true;
      }
      std::cout << "  L" << level << ": " << val << " file(s)\n";
    }
  }

  if (db->GetProperty("forge.sstables", &val) && !val.empty()) {
    std::cout << "\n[forge.sstables]\n" << val;
    if (val.back() != '\n') {
      std::cout << "\n";
    }
  }
  return 0;
}

void PrintBenchResult(std::string_view name, size_t ops, double seconds, size_t total_bytes) {
  double ops_per_sec = seconds > 0.0 ? static_cast<double>(ops) / seconds : 0.0;
  double mb_per_sec = seconds > 0.0
                          ? (static_cast<double>(total_bytes) / (1024.0 * 1024.0)) / seconds
                          : 0.0;
  std::cout << std::left << std::setw(20) << name << std::right << std::setw(10) << ops
            << " ops  " << std::fixed << std::setprecision(3) << std::setw(8) << seconds << " s  "
            << std::setprecision(0) << std::setw(10) << ops_per_sec << " ops/s  "
            << std::setprecision(2) << std::setw(8) << mb_per_sec << " MB/s\n";
}

std::string MakeBenchKey(size_t i) {
  std::ostringstream oss;
  oss << "bench_key_" << std::setw(10) << std::setfill('0') << i;
  return oss.str();
}

int CmdBench(forge::DB* db, const CliConfig& cfg, const std::vector<std::string>& args) {
  size_t count = 10000;
  if (args.size() > 2) {
    std::cerr << "Usage: bench [count]\n";
    return 1;
  }
  if (args.size() == 2) {
    if (!ParseSizeT(args[1], &count) || count == 0) {
      std::cerr << "Error: count must be a positive integer\n";
      return 1;
    }
  }

  const std::string value(128, 'v');
  forge::WriteOptions wo;
  wo.sync = cfg.sync_writes;
  forge::ReadOptions ro;
  ro.verify_checksums = cfg.verify_checksums;

  std::mt19937_64 rng(42);
  std::uniform_int_distribution<size_t> dist(0, count - 1);

  std::cout << "Running benchmark on " << cfg.db_path << " (" << count
            << " ops, 128-byte values)...\n\n";

  // 1. Sequential write
  {
    size_t bytes = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < count; ++i) {
      std::string k = MakeBenchKey(i);
      forge::Status s = db->Put(wo, k, value);
      if (!s.ok()) {
        std::cerr << "Error during seq write: " << s.ToString() << "\n";
        return 1;
      }
      bytes += k.size() + value.size();
    }
    auto t1 = std::chrono::steady_clock::now();
    PrintBenchResult("Sequential write", count,
                     std::chrono::duration<double>(t1 - t0).count(), bytes);
  }

  // 2. Random read
  {
    size_t bytes = 0;
    std::string out;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < count; ++i) {
      std::string k = MakeBenchKey(dist(rng));
      forge::Status s = db->Get(ro, k, &out);
      if (!s.ok()) {
        std::cerr << "Error during random read for '" << k << "': " << s.ToString() << "\n";
        return 1;
      }
      bytes += k.size() + out.size();
    }
    auto t1 = std::chrono::steady_clock::now();
    PrintBenchResult("Random read", count,
                     std::chrono::duration<double>(t1 - t0).count(), bytes);
  }

  // 3. Random write
  {
    size_t bytes = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < count; ++i) {
      std::string k = MakeBenchKey(dist(rng));
      forge::Status s = db->Put(wo, k, value);
      if (!s.ok()) {
        std::cerr << "Error during random write: " << s.ToString() << "\n";
        return 1;
      }
      bytes += k.size() + value.size();
    }
    auto t1 = std::chrono::steady_clock::now();
    PrintBenchResult("Random write", count,
                     std::chrono::duration<double>(t1 - t0).count(), bytes);
  }

  // 4. Full sequential scan
  {
    size_t seen = 0;
    size_t bytes = 0;
    forge::ReadOptions scan_ro = ro;
    scan_ro.fill_cache = false;
    auto t0 = std::chrono::steady_clock::now();
    std::unique_ptr<forge::Iterator> it(db->NewIterator(scan_ro));
    if (!it) {
      std::cerr << "Error: failed to create iterator for scan benchmark\n";
      return 1;
    }
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      bytes += it->key().size() + it->value().size();
      ++seen;
    }
    auto t1 = std::chrono::steady_clock::now();
    if (!it->status().ok()) {
      std::cerr << "Error during scan benchmark: " << it->status().ToString() << "\n";
      return 1;
    }
    PrintBenchResult("Full scan", seen, std::chrono::duration<double>(t1 - t0).count(), bytes);
  }

  return 0;
}

int DispatchCommand(std::unique_ptr<forge::DB>* db, const CliConfig& cfg,
                    const std::vector<std::string>& args) {
  if (args.empty()) {
    return 0;
  }
  const std::string& cmd = args[0];

  if (cmd == "help" || cmd == "--help" || cmd == "-h") {
    PrintCommandHelp(std::cout);
    return 0;
  }
  if (cmd == "destroy") {
    db->reset();
    forge::Status s = forge::DestroyDB(cfg.db_path, MakeOptions(cfg));
    if (!s.ok()) {
      std::cerr << "Error destroying DB: " << s.ToString() << "\n";
      return 1;
    }
    std::cout << "Destroyed database at " << cfg.db_path << "\n";
    return 0;
  }

  if (!(*db)) {
    forge::Status s = OpenDb(cfg, db);
    if (!s.ok()) {
      std::cerr << "Error opening DB '" << cfg.db_path << "': " << s.ToString() << "\n";
      return 1;
    }
  }

  if (cmd == "put") return CmdPut(db->get(), cfg, args);
  if (cmd == "get") return CmdGet(db->get(), cfg, args);
  if (cmd == "del" || cmd == "delete") return CmdDel(db->get(), cfg, args);
  if (cmd == "exists") return CmdExists(db->get(), cfg, args);
  if (cmd == "scan") return CmdScan(db->get(), cfg, args);
  if (cmd == "batch") return CmdBatch(db->get(), cfg, args);
  if (cmd == "compact") return CmdCompact(db->get());
  if (cmd == "flush") return CmdFlush(db->get());
  if (cmd == "stats") return CmdStats(db->get(), cfg);
  if (cmd == "bench") return CmdBench(db->get(), cfg, args);

  std::cerr << "Unknown command: " << cmd << "\nType 'help' for available commands.\n";
  return 1;
}

int RunRepl(const CliConfig& cfg) {
  std::unique_ptr<forge::DB> db;
  forge::Status s = OpenDb(cfg, &db);
  if (!s.ok()) {
    std::cerr << "Error opening DB '" << cfg.db_path << "': " << s.ToString() << "\n";
    return 1;
  }

  std::cout << "forge_cli interactive shell (db: " << cfg.db_path << ")\n"
            << "Type 'help' for commands, 'quit' to exit.\n";

  std::string line;
  while (true) {
    std::cout << "forge> " << std::flush;
    if (!std::getline(std::cin, line)) {
      std::cout << "\n";
      break;
    }
    std::vector<std::string> tokens = TokenizeLine(line);
    if (tokens.empty()) {
      continue;
    }
    if (tokens[0] == "quit" || tokens[0] == "exit") {
      break;
    }
    DispatchCommand(&db, cfg, tokens);
  }
  return 0;
}

bool ParseArgs(int argc, char* argv[], CliConfig* cfg, bool* show_help) {
  *show_help = false;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (cfg->args.empty()) {
      if (arg == "-h" || arg == "--help") {
        *show_help = true;
        return true;
      }
      if (arg == "--db" || arg == "-d") {
        if (i + 1 >= argc) {
          std::cerr << "Error: --db requires a path argument\n";
          return false;
        }
        cfg->db_path = argv[++i];
        continue;
      }
      if (arg.rfind("--db=", 0) == 0) {
        cfg->db_path = arg.substr(5);
        continue;
      }
      if (arg == "--sync") {
        cfg->sync_writes = true;
        continue;
      }
      if (arg == "--verify-checksums") {
        cfg->verify_checksums = true;
        continue;
      }
      if (arg == "--") {
        for (int j = i + 1; j < argc; ++j) {
          cfg->args.emplace_back(argv[j]);
        }
        break;
      }
    }
    cfg->args.push_back(std::move(arg));
  }
  return true;
}

}  // namespace

int main(int argc, char* argv[]) {
  CliConfig cfg;
  bool show_help = false;
  if (!ParseArgs(argc, argv, &cfg, &show_help)) {
    return 1;
  }
  if (show_help) {
    PrintUsage(std::cout, argc > 0 ? argv[0] : "forge_cli");
    return 0;
  }
  if (cfg.args.empty()) {
    return RunRepl(cfg);
  }

  std::unique_ptr<forge::DB> db;
  return DispatchCommand(&db, cfg, cfg.args);
}
