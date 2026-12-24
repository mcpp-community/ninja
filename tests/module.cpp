// The module as a program that builds in its own process uses it (modules/ninja.cppm).
import std;
import ninja;
import mcpplibs.os.platform;
import mcpplibs.mtest;

using namespace mcpplibs::mtest;
namespace fs = std::filesystem;

namespace {

struct Dir {
  fs::path at = fs::temp_directory_path() / std::format("ninja-module-{}", std::random_device{}());
  Dir() { fs::create_directories(at); }
  ~Dir() {
    std::error_code ec;
    fs::remove_all(at, ec);
  }
  void write(const char* name, std::string_view text) const { std::ofstream(at / name, std::ios::binary) << text; }
  std::string read(const char* name) const {
    std::ifstream in(at / name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }
};

// Commands of this test: `copy <from> <to>`, `fail`, run in this process beneath the directory of the graph.
struct Commands : ninja::CommandRunner {
  explicit Commands(fs::path dir, std::vector<std::string>* log) : dir(std::move(dir)), log(log) {}
  std::size_t CanRunMore() const override { return waiting.empty() ? 1 : 0; }
  bool StartCommand(ninja::Edge* edge) override {
    const auto command = edge->EvaluateCommand();
    log->push_back(command);
    ninja::CommandRunner::Result r;
    r.edge = edge;
    std::istringstream words(command);
    std::string verb, from, to;
    words >> verb >> from >> to;
    if (verb == "copy") {
      std::ofstream(dir / to, std::ios::binary) << std::ifstream(dir / from, std::ios::binary).rdbuf();
      if (const auto depfile = edge->GetUnescapedDepfile(); !depfile.empty())
        std::ofstream(dir / depfile) << to << ": " << from << " extra.h\n";
      r.status = ninja::ExitSuccess;
    } else {
      r.output = "it failed\n";
    }
    waiting.push_back(std::move(r));
    return true;
  }
  bool WaitForCommand(Result* result) override {
    if (waiting.empty()) return false;
    *result = std::move(waiting.front());
    waiting.erase(waiting.begin());
    return true;
  }

  fs::path dir;
  std::vector<std::string>* log;
  std::vector<Result> waiting;
};

struct Told : ninja::Reporter {
  void Say(Level, std::string_view text) override { said += std::string(text) + "\n"; }
  void BuildEdgeStarted(const ninja::Edge*, std::int64_t) override { ++started; }
  void BuildEdgeFinished(ninja::Edge*, std::int64_t, std::int64_t, ninja::ExitStatus status, const std::string& output) override {
    ++finished;
    if (status != ninja::ExitSuccess) failure = output;
  }
  std::string said, failure;
  int started = 0, finished = 0;
};

constexpr std::string_view kGraph =
    "rule copy\n  command = copy $in $out\n  depfile = $out.d\n  deps = gcc\n"
    "rule fail\n  command = fail\n"
    "build b: copy a\nbuild c: copy b\nbuild broken: fail a\ndefault c\n";

}  // namespace

UTest ABuildDirectoryIsBroughtUpToDateWhereItIs{"BuildDir.ABuildDirectoryIsBroughtUpToDateWhereItIs", [] {
  const Dir dir;
  dir.write("build.ninja", kGraph);
  dir.write("a", "text");
  dir.write("extra.h", "");
  const auto here = fs::current_path();
  std::vector<std::string> ran;
  const auto build = [&](const std::vector<std::string>& goals, Told& told) {
    auto graph = ninja::BuildDir::Open(dir.at.string());
    expect(fatal(graph.has_value())) << (graph ? "" : graph.error());
    return (*graph)->Build(goals, ninja::BuildConfig{}, told, std::make_unique<Commands>(dir.at, &ran));
  };
  Told first;
  const auto made = build({}, first);
  expect(eq(static_cast<int>(made.status), 0)) << made.why << first.said;
  expect(eq(ran, std::vector<std::string>{"copy a b", "copy b c"}));
  expect(eq(dir.read("c"), std::string("text")));
  expect(eq(first.started, 2) and eq(first.finished, 2));
  expect(fs::current_path() == here) << "the program's directory is its own";

  Told second;
  const auto again = build({}, second);
  expect(again.up_to_date) << again.why;
  expect(eq(ran.size(), std::size_t{2})) << "nothing ran twice";

  // What a command said it had read is an input from then on, and is asked of the log.
  auto graph = ninja::BuildDir::Open(dir.at.string(), {.read_only = true});
  expect(fatal(graph.has_value()));
  const auto read = (*graph)->DependenciesOf({"b"});
  expect(fatal(read.has_value() and eq(read->size(), std::size_t{1})));
  expect(eq(read->front().inputs, std::vector<std::string>{"a", "extra.h"}));
  expect(read->front().valid);
  expect((*graph)->UpToDate({}).value_or(false) and !(*graph)->UpToDate({"broken"}).value_or(true));
  const auto edges = (*graph)->EdgesOf({"c"});
  expect(fatal(edges.has_value() and eq(edges->size(), std::size_t{2})));
  expect(eq(edges->front()->EvaluateCommand(), std::string("copy a b"))) << "an edge comes after those it needs";
}};

UTest WhatFailsIsGivenBack{"BuildDir.WhatFailsIsGivenBack", [] {
  const Dir dir;
  dir.write("build.ninja", kGraph);
  dir.write("a", "text");
  std::vector<std::string> ran;
  auto graph = ninja::BuildDir::Open(dir.at.string());
  expect(fatal(graph.has_value()));
  Told told;
  const auto failed = (*graph)->Build({"broken"}, ninja::BuildConfig{}, told, std::make_unique<Commands>(dir.at, &ran));
  expect(ne(static_cast<int>(failed.status), 0));
  expect(eq(told.failure, std::string("it failed\n")));
  const auto unknown = (*graph)->Build({"nowhere"}, ninja::BuildConfig{}, told);
  expect(eq(unknown.why, std::string("unknown target 'nowhere'")));

  // Ninja ends its own process for this one.
  dir.write("build.ninja", "ninja_required_version = 99.0\n");
  const auto refused = ninja::BuildDir::Open(dir.at.string());
  expect(!refused and refused.error().contains("99.0")) << (refused ? "" : refused.error());
  dir.write("build.ninja", "rule r\n  command\n");
  const auto unreadable = ninja::BuildDir::Open(dir.at.string());
  expect(!unreadable and unreadable.error().contains("build.ninja:2")) << (unreadable ? "" : unreadable.error());
}};

// What a system decides is asked of the one the program runs upon: an ok image is one file for all of them.
UTest TheRulesAreThoseOfTheHost{"BuildDir.TheRulesAreThoseOfTheHost", [] {
  const bool host = ninja::g_windows_host;
  expect(eq(host, mcpplibs::os::host() == mcpplibs::os::platform::windows));
  const auto command = [](bool windows) {
    ninja::g_windows_host = windows;
    const Dir dir;
    dir.write("build.ninja", "rule cc\n  command = cc $in -o $out\nbuild out\\a.o: cc src\\.\\a$ b.c C$:/d.c\n");
    auto graph = ninja::BuildDir::Open(dir.at.string(), {.read_only = true});
    if (!graph) return graph.error();
    const auto edges = (*graph)->EdgesOf({windows ? "out/a.o" : "out\\a.o"});
    return edges && edges->size() == 1 ? edges->front()->EvaluateCommand() : std::string("no edge");
  };
  const auto windows = command(true), posix = command(false);
  std::string path = "C:\\x\\..\\y";
  std::uint64_t slashes = 0;
  ninja::g_windows_host = true;
  ninja::CanonicalizePath(&path, &slashes);
  ninja::g_windows_host = host;
  expect(eq(windows, std::string("cc \"src\\a b.c\" C:/d.c -o out\\a.o")));
  expect(eq(posix, std::string("cc 'src\\.\\a b.c' 'C:/d.c' -o 'out\\a.o'")));
  expect(eq(path, std::string("C:/y")));
}};

// A program builds several directories at once, each in a thread of its own.
UTest DirectoriesAreBuiltAtOnce{"BuildDir.DirectoriesAreBuiltAtOnce", [] {
  constexpr int kDirs = 4, kSteps = 200;
  std::vector<std::string> said(kDirs);
  {
    std::vector<std::jthread> builds;
    for (int d = 0; d < kDirs; ++d)
      builds.emplace_back([&, d] {
        const Dir dir;
        std::string graph = "rule copy\n  command = copy $in $out\n  depfile = $out.d\n  deps = gcc\n";
        for (int i = 0; i < kSteps; ++i) graph += std::format("build s{}: copy s{}\n", i + 1, i);
        dir.write("build.ninja", graph);
        dir.write("s0", std::format("text {}", d));
        dir.write("extra.h", "");
        std::vector<std::string> ran;
        Told told;
        auto opened = ninja::BuildDir::Open(dir.at.string());
        if (!opened) { said[d] = opened.error(); return; }
        const auto outcome = (*opened)->Build({}, ninja::BuildConfig{}, told, std::make_unique<Commands>(dir.at, &ran));
        said[d] = std::format("{} {} {}", static_cast<int>(outcome.status), ran.size(), dir.read(std::format("s{}", kSteps).c_str()));
      });
  }
  for (int d = 0; d < kDirs; ++d) expect(eq(said[d], std::format("0 {} text {}", kSteps, d)));
}};

// The branch's correction (ninja-build/ninja#2662). `n` finishes; the edge of the dyndep file `dd`, which waited for it
// with nothing to do, finishes with it; the file is loaded, and names `n` as an input of `out`: `n` gains a consumer
// while its consumers are walked. They are eight, so that the ninth moves the vector that holds them. A walk that goes
// on where they were most often still ends well, so the profile `asan` is what judges this case.
UTest AConsumerIsFoundWhileTheConsumersAreWalked{"BuildDir.AConsumerIsFoundWhileTheConsumersAreWalked", [] {
  constexpr int kOthers = 7;
  const Dir dir;
  std::string graph = "rule copy\n  command = copy $in $out\nbuild n: copy a\nbuild dd: copy dd.in || n\n"
                      "build out: copy b || dd\n  dyndep = dd\n";
  for (int i = 0; i < kOthers; ++i) graph += std::format("build o{}: copy b | n\n", i);
  dir.write("build.ninja", graph);
  dir.write("dd.in", "ninja_dyndep_version = 1\nbuild out: dyndep | n\n");
  dir.write("a", "text");
  dir.write("b", "text");
  const auto build = [&] {
    std::vector<std::string> ran;
    auto opened = ninja::BuildDir::Open(dir.at.string());
    expect(fatal(opened.has_value())) << (opened ? "" : opened.error());
    Told told;
    const auto outcome = (*opened)->Build({}, ninja::BuildConfig{}, told, std::make_unique<Commands>(dir.at, &ran));
    expect(eq(static_cast<int>(outcome.status), 0)) << outcome.why << told.said;
    std::ranges::sort(ran);
    return ran;
  };
  std::vector<std::string> expected{"copy a n", "copy b out"};
  for (int i = 0; i < kOthers; ++i) expected.push_back(std::format("copy b o{}", i));
  std::ranges::sort(expected);
  expect(eq(build().size(), expected.size() + 1));

  fs::last_write_time(dir.at / "a", fs::file_time_type::clock::now() + std::chrono::hours{1});
  expect(eq(build(), expected)) << "every consumer of `n`, the one found last with them, and not `dd`";
}};

// The branch's correction. The log of what the commands read is gone, and with it what `out`'s said: it runs again, up
// to date as it looks. The dyndep file `dd`, loaded in the middle of the build, has `out` looked at once more: it is
// still to run, and `user` waits for it, also when `z`, the other input of `user`, ends in between.
UTest AnEdgeWithoutItsRecordRunsBeforeWhatNeedsIt{"BuildDir.AnEdgeWithoutItsRecordRunsBeforeWhatNeedsIt", [] {
  // Two commands at once, and the first started ends first; the log has their ends too.
  struct TwoCommands : Commands {
    using Commands::Commands;
    std::size_t CanRunMore() const override { return 2 - waiting.size(); }
    bool WaitForCommand(Result* result) override {
      if (!Commands::WaitForCommand(result)) return false;
      log->push_back("end of " + result->edge->outputs_.front()->path());
      return true;
    }
  };
  const Dir dir;
  dir.write("build.ninja", "rule copy\n  command = copy $in $out\n"
                           "rule noted\n  command = copy $in $out\n  depfile = $out.d\n  deps = gcc\n"
                           "build dd: copy dd.in\nbuild z: copy a\n"
                           "build out: noted b || dd\n  dyndep = dd\n"
                           "build user: copy out | z\ndefault user\n");
  dir.write("dd.in", "ninja_dyndep_version = 1\nbuild out: dyndep\n");
  for (const char* file : {"a", "b", "extra.h"}) dir.write(file, "text");
  const auto build = [&] {
    std::vector<std::string> ran;
    auto opened = ninja::BuildDir::Open(dir.at.string());
    expect(fatal(opened.has_value())) << (opened ? "" : opened.error());
    Told told;
    const auto outcome = (*opened)->Build({}, ninja::BuildConfig{}, told, std::make_unique<TwoCommands>(dir.at, &ran));
    expect(eq(static_cast<int>(outcome.status), 0)) << outcome.why << told.said;
    return ran;
  };
  const std::vector<std::string> whole{"copy dd.in dd", "copy a z", "end of dd", "copy b out", "end of z",
                                       "end of out", "copy out user", "end of user"};
  expect(eq(build(), whole));
  expect(eq(build(), std::vector<std::string>{}));

  fs::remove(dir.at / ".ninja_deps");
  for (const char* file : {"a", "dd.in"}) fs::last_write_time(dir.at / file, fs::file_time_type::clock::now() + std::chrono::hours{1});
  expect(eq(build(), whole));
}};
