// ninja as a C++ module: `import ninja;`. mcpp builds with it in its own process.
//
// Two layers:
//
//   ninja::<Type>     ninja's own types, under the names its headers give them: the graph, the parser, the scan and
//                     the scheduler, the two logs, and the three interfaces its `main` fills in -- `CommandRunner`
//                     (how a command is started and awaited), `Status` (how a build is told of) and `DiskInterface`
//                     (what the graph's paths are on).
//   ninja::BuildDir   what ninja's `main` does with them, without a process of its own: a build directory is opened,
//                     goals are brought up to date, and its logs are asked what the `-t` tools print.
//
// Nothing here ends the process or changes its directory. What ninja reports by `Fatal` is a `FatalError`, which
// BuildDir gives back as text; the paths of a graph are taken beneath its directory by the disk interface.
//
// The host is the system the program runs upon (`mcpplibs::os::host()`), which a program built once for several systems
// (an ok image) learns when it starts: there its paths, its quoting and its time stamps are those ninja's own program
// has on that system, and either may go on with a directory the other built.
//
// Several directories may be built at once, each in a thread of its own. The `-d` topics (`g_explaining`, ...) and the
// pool `console` are the program's.
module;

#include <cstdarg>
#include <cstdio>

#include <algorithm>
#include <expected>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/build.h"
#include "../src/build_log.h"
#include "../src/clean.h"
#include "../src/clparser.h"
#include "../src/debug_flags.h"
#include "../src/depfile_parser.h"
#include "../src/deps_log.h"
#include "../src/disk_interface.h"
#include "../src/dyndep.h"
#include "../src/eval_env.h"
#include "../src/exit_status.h"
#include "../src/explanations.h"
#include "../src/graph.h"
#include "../src/jobserver.h"
#include "../src/json.h"
#include "../src/load_status.h"
#include "../src/manifest_parser.h"
#include "../src/metrics.h"
#include "../src/missing_deps.h"
#include "../src/state.h"
#include "../src/status.h"
#include "../src/string_piece.h"
#include "../src/timestamp.h"
#include "../src/util.h"
#include "../src/version.h"

export module ninja;

import mcpplibs.os.platform;

// --- ninja's own types ------------------------------------------------------

export namespace ninja {

// The graph.
using ::State;
using ::Node;
using ::Edge;
using ::EdgeCmp;
using ::EdgeSet;
using ::Pool;
using ::Rule;
using ::Env;
using ::BindingEnv;
using ::EvalString;
using ::InputsCollector;

// Its text.
using ::Parser;
using ::ManifestParser;
using ::ManifestParserOptions;
using ::PhonyCycleAction;
using ::kPhonyCycleActionWarn;
using ::kPhonyCycleActionError;
using ::StringPiece;

// What is out of date, and in which order it is made.
using ::DependencyScan;
using ::ImplicitDepLoader;
using ::Plan;
using ::Builder;
using ::BuildConfig;
using ::ExitStatus;
using ::ExitSuccess;
using ::ExitFailure;
using ::ExitInterrupted;
using ::Dyndeps;
using ::DyndepFile;
using ::DyndepLoader;

// The interfaces a program fills in.
using ::CommandRunner;
using ::Status;
using ::FileReader;
using ::DiskInterface;
using ::RealDiskInterface;
using ::Jobserver;

// The logs, and what compilers say of their inputs.
using ::BuildLog;
using ::BuildLogUser;
using ::DepsLog;
using ::LoadStatus;
using ::LOAD_ERROR;
using ::LOAD_SUCCESS;
using ::LOAD_NOT_FOUND;
using ::TimeStamp;
using ::DepfileParser;
using ::DepfileParserOptions;
using ::CLParser;

// The tools.
using ::Cleaner;
using ::MissingDependencyScanner;
using ::MissingDependencyScannerDelegate;
using ::MissingDependencyPrinter;
using ::Explanations;

// `-d` topics, and measurement.
using ::g_explaining;
using ::g_keep_depfile;
using ::g_keep_rsp;
using ::g_experimental_statcache;
using ::g_metrics;
using ::Metrics;
using ::Metric;
using ::ScopedMetric;

// Helpers whose results are part of a graph's meaning: a path as a graph holds it, a word as a shell reads it.
using ::CanonicalizePath;
using ::GetShellEscapedString;
using ::GetWin32EscapedString;
using ::EncodeJSONString;
using ::GetProcessorCount;
using ::GetLoadAverage;
using ::GetTimeMillis;
using ::StripAnsiEscapeCodes;
using ::g_windows_host;
using ::kNinjaVersion;
using ::ParseVersion;

}  // namespace ninja

// --- a build directory ------------------------------------------------------

export namespace ninja {

// What ninja ends its program with.
struct FatalError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The disk with a graph's relative paths beneath `root`, so that the program's own directory is left alone.
struct RootedDisk : RealDiskInterface {
  explicit RootedDisk(std::string root) : root_(std::move(root)) {}

  TimeStamp Stat(const std::string& path, std::string* err) const override;
  bool MakeDir(const std::string& path) override;
  bool WriteFile(const std::string& path, const std::string& contents, bool crlf_on_windows) override;
  FileReader::Status ReadFile(const std::string& path, std::string* contents, std::string* err) override;
  int RemoveFile(const std::string& path) override;

  // `path` where the system finds it.
  std::string At(const std::string& path) const;
  const std::string& root() const { return root_; }

 private:
  std::string root_;
};

// A `Status` whose messages are text and whose every member does nothing: a program overrides what it wants told.
struct Reporter : Status {
  enum class Level { kInfo, kWarning, kError };
  virtual void Say(Level, std::string_view) {}

  void EdgeAddedToPlan(const Edge*) override {}
  void EdgeRemovedFromPlan(const Edge*) override {}
  void BuildEdgeStarted(const Edge*, int64_t) override {}
  void BuildEdgeFinished(Edge*, int64_t, int64_t, ExitStatus, const std::string&) override {}
  void BuildStarted() override {}
  void BuildFinished() override {}
  void SetExplanations(Explanations*) override {}

  void Info(const char* msg, ...) final;
  void Warning(const char* msg, ...) final;
  void Error(const char* msg, ...) final;
};

class BuildDir : BuildLogUser {
 public:
  struct Options {
    std::string graph = "build.ninja";   // beneath the directory
    bool read_only = false;              // the logs are read, and nothing is built
    bool phony_cycle_should_err = false;
  };

  // The graph and the logs of `dir`, as a start of ninja there reads them; or why they cannot be.
  static std::expected<std::unique_ptr<BuildDir>, std::string> Open(const std::string& dir, Options options);
  static std::expected<std::unique_ptr<BuildDir>, std::string> Open(const std::string& dir) { return Open(dir, {}); }

  struct Outcome {
    ExitStatus status = ExitSuccess;   // or the exit code of the last command that failed
    bool up_to_date = false;           // nothing had to run
    std::string why;                   // why the build stopped, in ninja's words
  };
  // Brings `goals` up to date, the graph's defaults where none is named. `runner` starts the commands; without one
  // they are ninja's own children, in the program's directory. A graph that states how it is made is made first.
  Outcome Build(const std::vector<std::string>& goals, const BuildConfig& config, Status& status,
                std::unique_ptr<CommandRunner> runner = nullptr);

  // `-n`, for whether it says "no work to do": the goals are up to date, and nothing is run or written.
  std::expected<bool, std::string> UpToDate(const std::vector<std::string>& goals);

  // `-t deps`: what the commands of `goals` said they had read; of every output where none is named.
  struct Dependencies {
    std::string output;
    std::vector<std::string> inputs;
    TimeStamp recorded = 0;
    bool valid = false;   // the output is there, and is not newer than what was recorded of it
  };
  std::expected<std::vector<Dependencies>, std::string> DependenciesOf(const std::vector<std::string>& goals);

  // `-t commands`: the edges that make `goals`, each after those it needs.
  std::expected<std::vector<const Edge*>, std::string> EdgesOf(const std::vector<std::string>& goals);

  // `-t clean` and `-t cleandead`: how many files were removed, or that one could not be.
  std::expected<int, std::string> Clean(const BuildConfig& config, bool generator = false);
  std::expected<int, std::string> CleanDead(const BuildConfig& config);

  State& state() { return *state_; }
  BuildLog& build_log() { return *build_log_; }
  DepsLog& deps_log() { return *deps_log_; }
  RootedDisk& disk() { return disk_; }

 private:
  BuildDir(const std::string& dir, Options options) : options_(std::move(options)), disk_(dir) {}

  std::string Load();
  std::string LoadLogs();
  std::expected<std::vector<Node*>, std::string> NodesOf(const std::vector<std::string>& goals) const;
  Outcome Run(const std::vector<Node*>& goals, const BuildConfig& config, Status& status,
              std::unique_ptr<CommandRunner>& runner);
  bool IsPathDead(StringPiece path) const override;

  Options options_;
  RootedDisk disk_;
  std::unique_ptr<State> state_;
  std::unique_ptr<BuildLog> build_log_;
  std::unique_ptr<DepsLog> deps_log_;
};

}  // namespace ninja

module :private;

namespace ninja {
namespace {

// `Fatal` in a program that is not ninja: thrown, and given back by BuildDir. The host's rules: those of the system the
// program runs upon, which is the one it was built for except in an image.
const bool kStarted = [] {
  g_fatal_handler = [](const char* msg) { throw FatalError(msg); };
  g_windows_host = mcpplibs::os::host() == mcpplibs::os::platform::windows;
  return true;
}();

#ifdef _WIN32
constexpr bool kBuiltForWindows = true;
#else
constexpr bool kBuiltForWindows = false;
#endif

std::string Text(const char* msg, va_list ap) {
  va_list again;
  va_copy(again, ap);
  const int size = std::vsnprintf(nullptr, 0, msg, again);
  va_end(again);
  if (size <= 0) return {};
  std::string text(static_cast<size_t>(size) + 1, '\0');
  std::vsnprintf(text.data(), text.size(), msg, ap);
  text.pop_back();
  return text;
}

// The disk of a question: a Builder removes its lock when it goes, which may be the one of a build that runs.
struct AskedDisk final : RootedDisk {
  using RootedDisk::RootedDisk;
  int RemoveFile(const std::string&) override { return 1; }
};

// What `call` gives, or the text of the `Fatal` that ended it.
template <class Call>
auto Caught(Call call) -> decltype(call()) {
  try {
    return call();
  } catch (const FatalError& e) {
    return std::unexpected(std::string(e.what()));
  }
}

}  // namespace

std::string RootedDisk::At(const std::string& path) const {
  const bool rooted = path.starts_with('/') || (g_windows_host && (path.starts_with('\\') || path.substr(1, 1) == ":"));
  return root_.empty() || rooted ? path : root_ + "/" + path;
}
// In an image on Windows a time is nanoseconds since 1970; ninja's logs there hold tenths of a microsecond since 2000.
TimeStamp RootedDisk::Stat(const std::string& path, std::string* err) const {
  const TimeStamp time = RealDiskInterface::Stat(At(path), err);
  if (kBuiltForWindows || !g_windows_host || time <= 0) return time;
  constexpr TimeStamp kFrom1970To2000 = 946684800LL * 10000000;
  return std::max<TimeStamp>(time / 100 - kFrom1970To2000, 1);
}
bool RootedDisk::MakeDir(const std::string& path) { return RealDiskInterface::MakeDir(At(path)); }
bool RootedDisk::WriteFile(const std::string& path, const std::string& contents, bool crlf_on_windows) {
  if (kBuiltForWindows || !g_windows_host || !crlf_on_windows)
    return RealDiskInterface::WriteFile(At(path), contents, crlf_on_windows);
  std::string lines;
  for (const char c : contents) lines += c == '\n' ? "\r\n" : std::string(1, c);
  return RealDiskInterface::WriteFile(At(path), lines, false);
}
FileReader::Status RootedDisk::ReadFile(const std::string& path, std::string* contents, std::string* err) {
  return RealDiskInterface::ReadFile(At(path), contents, err);
}
int RootedDisk::RemoveFile(const std::string& path) { return RealDiskInterface::RemoveFile(At(path)); }

void Reporter::Info(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  Say(Level::kInfo, Text(msg, ap));
  va_end(ap);
}
void Reporter::Warning(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  Say(Level::kWarning, Text(msg, ap));
  va_end(ap);
}
void Reporter::Error(const char* msg, ...) {
  va_list ap;
  va_start(ap, msg);
  Say(Level::kError, Text(msg, ap));
  va_end(ap);
}

std::expected<std::unique_ptr<BuildDir>, std::string> BuildDir::Open(const std::string& dir, Options options) {
  (void)kStarted;
  return Caught([&]() -> std::expected<std::unique_ptr<BuildDir>, std::string> {
    std::unique_ptr<BuildDir> self(new BuildDir(dir, std::move(options)));
    if (auto why = self->Load(); !why.empty()) return std::unexpected(std::move(why));
    return self;
  });
}

std::string BuildDir::Load() {
  // The logs hold nodes of the graph, and are read again with it.
  deps_log_ = std::make_unique<DepsLog>();
  build_log_ = std::make_unique<BuildLog>();
  state_ = std::make_unique<State>();
  ManifestParserOptions parsing;
  if (options_.phony_cycle_should_err) parsing.phony_cycle_action_ = kPhonyCycleActionError;
  ManifestParser parser(state_.get(), &disk_, parsing);
  std::string err;
  if (!parser.Load(options_.graph, &err)) return err;
  return LoadLogs();
}

std::string BuildDir::LoadLogs() {
  const std::string build_dir = state_->bindings_.LookupVariable("builddir");
  const std::string prefix = build_dir.empty() ? std::string() : build_dir + "/";
  if (!prefix.empty() && !options_.read_only && !disk_.MakeDirs(prefix + ".") && errno != EEXIST)
    return "creating build directory " + build_dir;
  const std::string build_log = disk_.At(prefix + ".ninja_log"), deps_log = disk_.At(prefix + ".ninja_deps");
  // A log that was read may have a warning in `err`: a version that is begun anew, a record that was cut short.
  std::string err;
  if (build_log_->Load(build_log, &err) == LOAD_ERROR) return "loading build log " + build_log + ": " + err;
  err.clear();
  if (deps_log_->Load(deps_log, state_.get(), &err) == LOAD_ERROR) return "loading deps log " + deps_log + ": " + err;
  err.clear();
  if (options_.read_only) return {};
  if (!build_log_->OpenForWrite(build_log, *this, &err)) return "opening build log: " + err;
  if (!deps_log_->OpenForWrite(deps_log, &err)) return "opening deps log: " + err;
  // How long each edge took, by which the longest chain is started first.
  for (Edge* edge : state_->edges_)
    for (Node* out : edge->outputs_)
      if (const auto* entry = build_log_->LookupByOutput(out->path())) {
        edge->prev_elapsed_time_millis = entry->end_time - entry->start_time;
        break;
      }
  return {};
}

bool BuildDir::IsPathDead(StringPiece path) const {
  const Node* node = state_->LookupNode(path);
  if (node && node->in_edge()) return false;
  // As ninja's own: an output of a generated graph that is not there is kept in the log while its file is.
  std::string err;
  return disk_.Stat(path.AsString(), &err) == 0;
}

std::expected<std::vector<Node*>, std::string> BuildDir::NodesOf(const std::vector<std::string>& goals) const {
  std::string err;
  if (goals.empty()) {
    auto nodes = state_->DefaultNodes(&err);
    if (!err.empty()) return std::unexpected(err);
    return nodes;
  }
  std::vector<Node*> nodes;
  for (std::string path : goals) {
    if (path.empty()) return std::unexpected("empty path");
    uint64_t slash_bits = 0;
    CanonicalizePath(&path, &slash_bits);
    Node* node = state_->LookupNode(path);
    if (!node) return std::unexpected("unknown target '" + Node::PathDecanonicalized(path, slash_bits) + "'");
    nodes.push_back(node);
  }
  return nodes;
}

BuildDir::Outcome BuildDir::Run(const std::vector<Node*>& goals, const BuildConfig& config, Status& status,
                                std::unique_ptr<CommandRunner>& runner) {
  Builder builder(state_.get(), config, build_log_.get(), deps_log_.get(), &disk_, &status, GetTimeMillis());
  // Given back at the end: a build may need a second pass over a graph that was made again.
  struct Lent {
    std::unique_ptr<CommandRunner>&inside, &owner;
    ~Lent() {
      if (inside) inside->Abort();
      owner = std::move(inside);
    }
  };
  const bool lent = runner != nullptr;
  builder.command_runner_ = std::move(runner);
  std::unique_ptr<CommandRunner> none;
  Lent back{builder.command_runner_, lent ? runner : none};

  std::string err;
  disk_.AllowStatCache(g_experimental_statcache);
  for (Node* goal : goals)
    if (!builder.AddTarget(goal, &err) && !err.empty()) return {ExitFailure, false, err};
  disk_.AllowStatCache(false);   // a `restat` rule asks again
  if (builder.AlreadyUpToDate()) return {ExitSuccess, true, {}};
  const ExitStatus status_of_it = builder.Build(&err);
  return {status_of_it, false, err};
}

BuildDir::Outcome BuildDir::Build(const std::vector<std::string>& goals, const BuildConfig& config, Status& status,
                                  std::unique_ptr<CommandRunner> runner) {
  if (options_.read_only) return {ExitFailure, false, "the build directory was opened to be read"};
  try {
    // As ninja's `main`: a graph that is an output of its own is made and read until it stands.
    constexpr int kTries = 100;
    for (int i = 0; i < kTries; ++i) {
      std::string path = options_.graph;
      uint64_t slash_bits = 0;
      CanonicalizePath(&path, &slash_bits);
      if (Node* graph = state_->LookupNode(path); graph && graph->in_edge()) {
        auto made = Run({graph}, config, status, runner);
        if (made.status != ExitSuccess) return made;
        if (!made.up_to_date && graph->dirty()) {
          if (config.dry_run) return made;
          if (auto why = Load(); !why.empty()) return {ExitFailure, false, why};
          continue;
        }
        state_->Reset();
      }
      const auto nodes = NodesOf(goals);
      if (!nodes) return {ExitFailure, false, nodes.error()};
      return Run(*nodes, config, status, runner);
    }
    return {ExitFailure, false, "'" + options_.graph + "' is still out of date after it was made again"};
  } catch (const FatalError& e) {
    return {ExitFailure, false, e.what()};
  }
}

std::expected<bool, std::string> BuildDir::UpToDate(const std::vector<std::string>& goals) {
  return Caught([&]() -> std::expected<bool, std::string> {
    const auto nodes = NodesOf(goals);
    if (!nodes) return std::unexpected(nodes.error());
    BuildConfig config;
    config.dry_run = true;
    Reporter untold;
    AskedDisk disk(disk_.root());
    Builder builder(state_.get(), config, build_log_.get(), deps_log_.get(), &disk, &untold, GetTimeMillis());
    std::string err;
    for (Node* goal : *nodes)
      if (!builder.AddTarget(goal, &err) && !err.empty()) return std::unexpected(err);
    return builder.AlreadyUpToDate();
  });
}

std::expected<std::vector<BuildDir::Dependencies>, std::string> BuildDir::DependenciesOf(
    const std::vector<std::string>& goals) {
  return Caught([&]() -> std::expected<std::vector<Dependencies>, std::string> {
    std::vector<Node*> nodes;
    if (goals.empty()) {
      for (Node* node : deps_log_->nodes())
        if (DepsLog::IsDepsEntryLiveFor(node)) nodes.push_back(node);
    } else if (auto named = NodesOf(goals); named) {
      nodes = std::move(*named);
    } else {
      return std::unexpected(named.error());
    }
    std::vector<Dependencies> out;
    for (Node* node : nodes) {
      const DepsLog::Deps* deps = deps_log_->GetDeps(node);
      if (!deps) continue;
      std::string err;
      const TimeStamp mtime = disk_.Stat(node->path(), &err);
      Dependencies& d = out.emplace_back();
      d.output = node->path();
      d.recorded = deps->mtime;
      d.valid = mtime > 0 && mtime <= deps->mtime;
      for (int i = 0; i < deps->node_count; ++i) d.inputs.push_back(deps->nodes[i]->path());
    }
    return out;
  });
}

std::expected<std::vector<const Edge*>, std::string> BuildDir::EdgesOf(const std::vector<std::string>& goals) {
  return Caught([&]() -> std::expected<std::vector<const Edge*>, std::string> {
    const auto nodes = NodesOf(goals);
    if (!nodes) return std::unexpected(nodes.error());
    std::vector<const Edge*> out;
    EdgeSet seen;
    // An edge is met twice on the stack: before its inputs, and after them.
    std::vector<std::pair<Edge*, bool>> stack;
    const auto meet = [&](Node* node) {
      if (Edge* edge = node->in_edge(); edge && !seen.contains(edge)) stack.emplace_back(edge, false);
    };
    for (Node* goal : *nodes) {
      meet(goal);
      while (!stack.empty()) {
        const auto [edge, inputs_done] = stack.back();
        stack.pop_back();
        if (inputs_done) {
          if (!edge->is_phony()) out.push_back(edge);
          continue;
        }
        if (!seen.insert(edge).second) continue;
        stack.emplace_back(edge, true);
        std::for_each(edge->inputs_.rbegin(), edge->inputs_.rend(), meet);
      }
    }
    return out;
  });
}

std::expected<int, std::string> BuildDir::Clean(const BuildConfig& config, bool generator) {
  return Caught([&]() -> std::expected<int, std::string> {
    Cleaner cleaner(state_.get(), config, &disk_);
    if (cleaner.CleanAll(generator) != 0) return std::unexpected("a file could not be removed");
    return cleaner.cleaned_files_count();
  });
}

std::expected<int, std::string> BuildDir::CleanDead(const BuildConfig& config) {
  return Caught([&]() -> std::expected<int, std::string> {
    Cleaner cleaner(state_.get(), config, &disk_);
    if (cleaner.CleanDead(build_log_->entries()) != 0) return std::unexpected("a file could not be removed");
    return cleaner.cleaned_files_count();
  });
}

}  // namespace ninja
