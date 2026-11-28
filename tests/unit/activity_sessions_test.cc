// Copyright 2026 Timon Gentzsch

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "include/agent/activity.h"
#include "include/agent/session_links.h"
#include "include/agent/session_search.h"
#include "include/agent/transcript.h"
#include "include/app/agent_tools.h"
#include "include/app/folder_overview.h"
#include "include/app/launch.h"
#include "include/app/session.h"
#include "include/app/session_host.h"
#include "include/core/capture.h"
#include "include/core/config.h"
#include "include/core/defaults.h"
#include "include/core/env.h"
#include "include/core/file_watch.h"
#include "include/core/fs.h"
#include "include/core/limits.h"
#include "include/core/mailbox.h"
#include "include/core/output_buffer.h"
#include "include/core/platform.h"
#include "include/core/signals.h"
#include "include/core/steering.h"
#include "include/tools/registry.h"
#include "include/tools/shell.h"
#include "tests/unit/test_support.h"

namespace uagent {
namespace {
// A command held here prints nothing until Open(), so its first output is
// still to come when the call that started it has returned.
class Gate {
 public:
  ~Gate() { unlink(path_.c_str()); }
  std::string Hold(const std::string& command) const {
    return "while [ ! -e '" + path_ + "' ]; do sleep 0.01; done; " + command;
  }
  void Open() const { std::ofstream{path_}; }

 private:
  std::string path_ =
      (std::filesystem::temp_directory_path() /
       ("uagent-gate-" + std::to_string(getpid()) + "-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count())))
          .string();
};

// Blocks until the activity behind `job` has drained its output, or until the
// timeout expires; returns whether it drained.
inline bool WaitForActivityDrain(
    ActivitySupervisor& supervisor, const Activity& job,
    std::chrono::milliseconds timeout =
        std::chrono::milliseconds(BudgetMs(2000))) {
  if (!job.session) return false;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(job.session->mutex);
      if (job.session->state == ActivityState::kDrained) return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) return false;
    const uint64_t generation = supervisor.Generation();
    supervisor.WaitForChange(generation, deadline);
  }
}

// The completion notes the model reads: each header over its output.
std::vector<std::string> CompletionNotes(ActivitySupervisor& supervisor) {
  std::vector<std::string> notes;
  for (const ActivityCompletion& completion :
       ActivityTakeCompletedDetails(supervisor)) {
    notes.push_back(ActivityCompletionText(completion, completion.output));
  }
  return notes;
}

}  // namespace

TEST_CASE(TestSignalAndFileWatch) {
  RequestAbort();
  ClearAbort();
  pollfd stale_abort = {AbortWakeFd(), POLLIN, 0};
  CHECK(poll(&stale_abort, 1, 0) == 1);
  NormalizeAbortWake();
  stale_abort.revents = 0;
  CHECK(poll(&stale_abort, 1, 0) == 0);

  int terminal_wake[2] = {-1, -1};
  CHECK(pipe(terminal_wake) == 0);
  if (terminal_wake[0] >= 0) {
    SetTerminalWakeFd(terminal_wake[1]);
    InstallSigwinchHandler();
    raise(SIGWINCH);
    pollfd resize_event = {terminal_wake[0], POLLIN, 0};
    CHECK(poll(&resize_event, 1, 100) == 1);
    char wake_byte = 0;
    CHECK(read(terminal_wake[0], &wake_byte, 1) == 1);

    // A process-directed SIGINT can land on a worker, so the UI must receive
    // its own wake instead of relying on poll returning EINTR in that thread.
    SetQuitGesture(true);
    std::thread interrupted([] { SigintHandler(SIGINT); });
    resize_event.revents = 0;
    CHECK(poll(&resize_event, 1, 1000) == 1);
    interrupted.join();
    SetQuitGesture(false);
    CHECK(TakeIdleInterrupt());
    CHECK(!TakeIdleInterrupt());
    SetTerminalWakeFd(-1);
    close(terminal_wake[0]);
    close(terminal_wake[1]);
    g_terminal_resized = 0;
  }

  FileWaitResult missing_file = WaitForFileChange(
      "/tmp/uagent-file-watch-does-not-exist", {},
      std::chrono::steady_clock::now() + std::chrono::milliseconds(30));
  CHECK(missing_file == FileWaitResult::kTimedOut);

  char watched_path[] = "/tmp/uagent-file-watch-XXXXXX";
  int watched_fd = mkstemp(watched_path);
  CHECK(watched_fd >= 0);
  if (watched_fd >= 0) {
    FileStamp observed = SnapshotFile(watched_path);
    FileWaitResult file_changed = FileWaitResult::kTimedOut;
    std::thread watcher([&] {
      file_changed = WaitForFileChange(
          watched_path, observed,
          std::chrono::steady_clock::now() + std::chrono::seconds(2));
    });
    CHECK(write(watched_fd, "x", 1) == 1);
    watcher.join();
    CHECK(file_changed == FileWaitResult::kChanged);

    // A write between processing state and opening the watcher must wake the
    // host too. Sampling only on entry would mistake these bytes for old data.
    observed = SnapshotFile(watched_path);
    CHECK(write(watched_fd, "queued", 6) == 6);
    CHECK(WaitForAnyFileChange(
              {watched_path},
              std::chrono::steady_clock::now() + std::chrono::seconds(2), -1,
              {{watched_path, observed}}) == FileWaitResult::kChanged);

    observed = SnapshotFile(watched_path);
    FileWaitResult steering_changed = FileWaitResult::kTimedOut;
    std::thread steering_watcher([&] {
      steering_changed = WaitForFileChange(
          watched_path, observed,
          std::chrono::steady_clock::now() + std::chrono::seconds(2));
    });
    SteeringState().Queue("watch steering");
    steering_watcher.join();
    CHECK(steering_changed == FileWaitResult::kSteering);
    std::vector<Steering::Message> watch_steering =
        SteeringState().TakeMessages();
    CHECK(watch_steering.size() == 1 &&
          watch_steering[0].text == "watch steering");

    SteeringState().Queue("first");
    SteeringState().Queue("second");
    std::vector<Steering::Message> queued = SteeringState().TakeMessages();
    CHECK(queued.size() == 2 && queued[0].text == "first" &&
          queued[1].text == "second");
    CHECK(SteeringState().QueuedCount() == 0);

    SteeringState().Queue("deferred", "", false);
    SteeringState().Queue("auto", "first-id");
    SteeringState().Queue("later", "second-id", true, json::array({"a"}));
    std::optional<Steering::Message> next = SteeringState().TakeNextAutoStart();
    CHECK(next && next->text == "auto" && next->request_id == "first-id");
    std::vector<Steering::Message> rest = SteeringState().TakeMessages();
    CHECK(rest.size() == 2 && rest[0].text == "deferred" &&
          rest[1].text == "later" && rest[1].request_id == "second-id" &&
          rest[1].attachments.size() == 1);
    CHECK(!SteeringState().TakeNextAutoStart());

    // "Queue next" waits out the running turn; the turn's end starts it.
    SteeringState().Queue(
        {.text = "next", .request_id = "", .after_turn = true});
    SteeringState().Queue("steer");
    CHECK(SteeringState().SteerCount() == 1 && SteeringYieldRequested());
    std::vector<Steering::Message> now = SteeringState().TakeMessages();
    CHECK(now.size() == 1 && now[0].text == "steer");
    CHECK(SteeringState().QueuedCount() == 1 && !SteeringYieldRequested());
    next = SteeringState().TakeNextAutoStart();
    CHECK(next && next->text == "next");
    // Insert promotes the same payload; a stale click cannot interrupt a step.
    SteeringState().Queue(
        {.text = "held", .request_id = "held-id", .after_turn = true});
    SteeringState().Queue({.text = "insert",
                           .request_id = "insert-id",
                           .attachments = json::array({"file"}),
                           .after_turn = true});
    CHECK(!SteeringState().InsertNow("missing"));
    CHECK(!SteeringState().Requested());
    CHECK(SteeringState().InsertNow("insert-id"));
    CHECK(SteeringState().Requested());
    now = SteeringState().TakeMessages();
    CHECK(now.size() == 1 && now[0].request_id == "insert-id" &&
          now[0].attachments == json::array({"file"}) && !now[0].after_turn);
    CHECK(SteeringState().Take());
    CHECK(!SteeringState().InsertNow("insert-id"));
    CHECK(!SteeringState().Requested());
    CHECK(SteeringState().Recall("held-id"));
    close(watched_fd);
    unlink(watched_path);
  }

  // A catalogue change wakes the host so it can watch a newly introduced
  // project path, whose file did not exist during the first wait.
  char project_root[] = "/tmp/uagent-watch-project-XXXXXX";
  REQUIRE(mkdtemp(project_root) != nullptr);
  int catalogue_wake[2] = {-1, -1};
  REQUIRE(pipe(catalogue_wake) == 0);
  const std::string prompt = std::string(project_root) + "/AGENTS.md";
  FileWaitResult catalogue_changed = FileWaitResult::kTimedOut;
  std::thread catalogue_watcher([&] {
    catalogue_changed = WaitForAnyFileChange(
        {prompt}, std::chrono::steady_clock::now() + std::chrono::seconds(2),
        catalogue_wake[0]);
  });
  CHECK(write(catalogue_wake[1], "x", 1) == 1);
  catalogue_watcher.join();
  CHECK(catalogue_changed == FileWaitResult::kInterrupted);
  char byte = 0;
  CHECK(read(catalogue_wake[0], &byte, 1) == 1);

  // The stamp taken before the watcher starts counts a write that beats it.
  const std::map<std::string, FileStamp> absent = {
      {prompt, SnapshotFile(prompt)}};
  FileWaitResult prompt_changed = FileWaitResult::kTimedOut;
  std::thread prompt_watcher([&] {
    prompt_changed =
        WaitForAnyFileChange({prompt},
                             std::chrono::steady_clock::now() +
                                 std::chrono::milliseconds(BudgetMs(2000)),
                             catalogue_wake[0], absent);
  });
  CreatePrivateDirectories(std::filesystem::path(prompt).parent_path());
  std::ofstream(prompt) << R"({"prompt":"changed externally"})";
  prompt_watcher.join();
  CHECK(prompt_changed == FileWaitResult::kChanged);

  std::vector<std::string> converging(512);
  for (size_t i = 0; i < converging.size(); ++i) {
    converging[i] = std::string(project_root) + "/missing/" +
                    std::to_string(i) + "/prompt.json";
  }
  FileWaitResult duplicate_changed = FileWaitResult::kTimedOut;
  std::thread duplicate_watcher([&] {
    duplicate_changed = WaitForAnyFileChange(
        converging, std::chrono::steady_clock::now() + std::chrono::seconds(2),
        catalogue_wake[0]);
  });
  CHECK(write(catalogue_wake[1], "x", 1) == 1);
  duplicate_watcher.join();
  CHECK(duplicate_changed == FileWaitResult::kInterrupted);
  CHECK(read(catalogue_wake[0], &byte, 1) == 1);

  close(catalogue_wake[0]);
  close(catalogue_wake[1]);
  std::error_code remove_error;
  std::filesystem::remove_all(project_root, remove_error);
}

TEST_CASE(TestActivityBufferAndAdmission) {
  HeadTailBuffer buffer(10);
  buffer.Push("abcdefghij");
  buffer.Push("klmnop");
  CHECK(buffer.Snapshot().starts_with("abcde"));
  CHECK(buffer.Snapshot().ends_with("lmnop"));
  CHECK(buffer.Snapshot().find("6 bytes omitted") != std::string::npos);
  CHECK(!buffer.Drain().empty());
  CHECK(buffer.Drain().empty());
  // Byte by byte past twice its tail, the buffer keeps and counts what one
  // trimmed on every push would: the tail is compacted only now and then.
  HeadTailBuffer amortised(10);
  HeadTailBuffer at_once(10);
  std::string pushed;
  for (char letter = 'a'; letter <= 'z'; ++letter) {
    amortised.Push(std::string(1, letter));
    pushed += letter;
    at_once = HeadTailBuffer(10);
    at_once.Push(pushed);
    CHECK(amortised.Snapshot() == at_once.Snapshot());
  }
  CHECK(amortised.Snapshot().find("16 bytes omitted") != std::string::npos);

  HeadTailBuffer multibyte(9);
  multibyte.Push("ééééééééé");
  CHECK(multibyte.Snapshot().find("\xc3\n") == std::string::npos);
  CHECK(multibyte.Snapshot().find("\n\xa9") == std::string::npos);

  // The status row asks for one line and must not pay for the megabyte behind
  // it, so the tail is read where it lands rather than through Snapshot().
  HeadTailBuffer progress;
  CHECK(progress.TailLine().empty());
  progress.Push("· reading\n· writing\n");
  CHECK(progress.TailLine() == "· writing");
  // A process that just printed a newline has not stopped saying what it was
  // saying: trailing blanks name the line before them.
  progress.Push("\n  \n");
  CHECK(progress.TailLine() == "· writing");
  // Bounded at a codepoint boundary, never mid-sequence.
  HeadTailBuffer wide;
  wide.Push("ααα\n");
  CHECK(wide.TailLine(3) == "α");
  // Past the budget the newest bytes are all that survive, and the line comes
  // from those rather than from the prefix the buffer also kept.
  HeadTailBuffer spilled(10);
  spilled.Push("first\nsecond\nthird");
  CHECK(spilled.TailLine() == "third");

  // A row reads its activity's newest line. Looking is not draining: the
  // tool that joins it still needs every byte the transcript holds.
  ActivitySupervisor delegating;
  auto delegated = std::make_shared<ActivitySession>();
  {
    std::lock_guard<std::mutex> lock(delegated->mutex);
    delegated->transcript.Push("· reading\n· writing\n");
  }
  CHECK(delegating.TryAdd({.pid = 899980, .cmd = "child", .session = delegated},
                          4));
  CHECK(delegating.ActivityViews()[0]["progress"] == "· writing");
  {
    std::lock_guard<std::mutex> lock(delegated->mutex);
    delegated->transcript.Push("done\n");
  }
  const int64_t delegated_id = ActivityId(delegating.Snapshot()[0]);
  const json first_inspection = delegating.InspectActivity(delegated_id);
  CHECK(first_inspection == delegating.InspectActivity(delegated_id));
  CHECK(first_inspection["command"] == "child");
  CHECK(JsonValue(first_inspection, "output", "").find("done") !=
        std::string::npos);
  {
    std::lock_guard lock(delegated->mutex);
    delegated->state = ActivityState::kExited;
    delegated->wait_status = 0;
    delegated->exited_at = std::chrono::steady_clock::now();
  }
  CHECK(delegating.ActivityViews()[0]["status"] == "finishing");

  ActivitySupervisor counted;
  CHECK(counted.TryAdd({.pid = 899970, .cmd = "backgrounded"}, 8));
  CHECK(counted.TryAdd(
      {.pid = 899971, .cmd = "server", .kind = ActivityKind::kDetached}, 8));
  std::optional<ActivityReservation> waiting = counted.ReserveActivity(8);
  REQUIRE(waiting.has_value());
  REQUIRE(waiting->Register({.pid = 899972, .cmd = "waited on"}).has_value());
  const session::ActivityCounts counts =
      session::CountActivities({{"activities", counted.ActivityViews()}});
  CHECK(counts.foreground == 1);
  CHECK(counts.background == 2);

  ActivitySupervisor admission;
  std::optional<ActivityReservation> first_slot = admission.ReserveActivity(1);
  CHECK(first_slot.has_value());
  CHECK(!admission.ReserveActivity(1).has_value());
  CHECK(!admission.TryAdd({.pid = 899999, .cmd = "busy"}, 1));
  first_slot.reset();
  CHECK(admission.ReserveActivity(1).has_value());

  // The id is fixed at reservation, so a log can be named after it before the
  // job exists, and it is the id the job actually commits under.
  ActivitySupervisor reserved;
  std::optional<ActivityReservation> early = reserved.ReserveActivity(4);
  std::optional<ActivityReservation> later = reserved.ReserveActivity(4);
  REQUIRE(early.has_value());
  REQUIRE(later.has_value());
  CHECK(early->Id() > 0 && later->Id() > early->Id());
  const int64_t promised = early->Id();
  std::optional<int64_t> committed =
      early->Register({.pid = 899997, .cmd = "reserved", .id = promised});
  REQUIRE(committed.has_value());
  CHECK(*committed == promised);

  ActivitySupervisor retained;
  std::vector<int64_t> retained_ids;
  for (int index = 0; index < 17; ++index) {
    auto session = std::make_shared<ActivitySession>();
    CHECK(retained.TryAdd({.pid = static_cast<pid_t>(900000 + index),
                           .cmd = "done",
                           .session = session},
                          32));
    int64_t id = ActivityId(retained.Snapshot().back());
    retained_ids.push_back(id);
    {
      std::lock_guard<std::mutex> lock(session->mutex);
      CHECK(TransitionActivityLocked(*session, ActivityState::kExited));
      CHECK(TransitionActivityLocked(*session, ActivityState::kDrained));
    }
    std::optional<Activity> completed = retained.Take(id, /*retain=*/true);
    REQUIRE(completed.has_value());
    CHECK(retained.Find(id).has_value());
    CHECK(!retained.InspectActivity(id).contains("error"));
    CHECK(!retained.IsLive(id));
    CHECK(!retained.Take(id, /*retain=*/true).has_value());
  }
  CHECK(!retained.Find(retained_ids.front()).has_value());
  CHECK(retained.Find(retained_ids.back()).has_value());
}

TEST_CASE(TestRootCommands) {
  CHECK(RootCommand("echo 'a b'", "", true, "N1") ==
        "sudo -k -S -p N1 -- bash -o pipefail -c 'echo '\\''a b'\\'''");
  CHECK(RootCommand("ls", "me@box", true, "N1") ==
        "ssh -o BatchMode=yes -t -- 'me@box' 'sudo -k -S -p N1 -- bash -o "
        "pipefail -c '\\''ls'\\'''");
  CHECK(RootCommand("ls", "me@box", false, "N1").find(" -t ") ==
        std::string::npos);
  CHECK(RootCommand("cat", "", false, "N1") ==
        "sudo -k -S -p N1 -- bash -o pipefail -c 'exec </dev/null; cat'");
  // Without a nonce sudo asks for nothing, and fails rather than prompt.
  CHECK(RootCommand("cat", "", false, "") ==
        "sudo -n -- bash -o pipefail -c 'exec </dev/null; cat'");

  // The prompt is cut out wherever reads split it, answered once, and a
  // second one wipes the secret.
  int fds[2] = {-1, -1};
  REQUIRE(pipe(fds) == 0);
  Fd read_end(fds[0]);
  ActivitySession session;
  session.input_fd.Reset(fds[1]);
  session.nonce = "abcd1234";
  session.secret = std::make_shared<std::string>("pass1");
  CHECK(AnswerRootPrompt(session, "hello ab") == "hello ");
  CHECK(AnswerRootPrompt(session, "cd1234world") == "world");
  std::array<char, 16> answer{};
  CHECK(read(read_end.Get(), answer.data(), answer.size()) == 6);
  CHECK(std::string(answer.data(), 6) == "pass1\n");
  CHECK(!session.input_fd);  // without a terminal, stdin ends after it
  CHECK(AnswerRootPrompt(session, "a") == "a");  // nothing held once answered
  CHECK(AnswerRootPrompt(session, "x pass1 y") == "x *** y");
  CHECK(AnswerRootPrompt(session, "abcd1234").empty());
  CHECK(session.secret->empty());
  {
    std::lock_guard lock(session.mutex);
    CHECK(session.secret_rejected);
  }

  // The whole way through, against a sudo that reads as the real one does.
  char bin[] = "/tmp/uagent-sudo-XXXXXX";
  REQUIRE(mkdtemp(bin) != nullptr);
  {
    std::ofstream sudo(std::string(bin) + "/sudo");
    // The probe `sudo -n true` names no `--`: it passes only where sudo
    // asks for nothing.
    sudo << "#!/bin/sh\n"
            "case \" $* \" in *\" -- \"*) ;; *) [ -n \"$SUDO_OPEN\" ]; exit;; "
            "esac\n"
            "while [ \"$1\" != -- ]; do\n"
            "  [ \"$1\" = -p ] && { shift; prompt=$1; }; shift\n"
            "done; shift\n"
            "[ -n \"$SUDO_OPEN\" ] && exec \"$@\"\n"
            "for try in 1 2 3; do\n"
            "  [ -t 0 ] && stty -echo; printf %s \"$prompt\" >&2\n"
            "  IFS= read -r line || exit 1; [ -t 0 ] && stty echo\n"
            "  [ \"$line\" = right ] && exec \"$@\"\n"
            "done; exit 1\n";
  }
  std::filesystem::permissions(std::string(bin) + "/sudo",
                               std::filesystem::perms::owner_all);
  ScopedEnv path("PATH", std::string(bin) + ":" + EnvStr("PATH"));
  std::string typed = "right";
  int asked = 0;
  ActivitySupervisor processes;
  std::vector<Tool> tools =
      BuiltinTools(processes, CanonicalAccessPath("."),
                   [&](const std::string&) -> std::shared_ptr<std::string> {
                     ++asked;
                     if (typed.empty()) return nullptr;
                     return std::make_shared<std::string>(typed);
                   });
  const Tool* run = FindTool(tools, "run");
  REQUIRE(run != nullptr);
  ToolContext context{std::chrono::steady_clock::now() +
                      std::chrono::seconds(20)};
  // Without a terminal stdin ends after the password; with one the command
  // has the terminal.
  for (bool tty : {false, true}) {
    ToolResult ran =
        run->run({{"command", tty ? "[ -t 0 ] && echo ran" : "echo ran; cat"},
                  {"root", true},
                  {"tty", tty},
                  {"yield_ms", 0}},
                 context);
    CHECK(ran.Ok());
    CHECK(ran.output.find("ran") != std::string::npos);
    CHECK(ran.output.find("right") == std::string::npos);
  }
  // A sudo that asks for nothing leaves the command no stdin to wait on.
  {
    ScopedEnv open("SUDO_OPEN", "1");
    ToolResult ran = run->run(
        {{"command", "cat; echo ran"}, {"root", true}, {"yield_ms", 0}},
        context);
    CHECK(ran.Ok() && ran.output.find("ran") != std::string::npos);
  }
  typed = "wrong";
  for (bool tty : {false, true}) {
    ToolResult refused = run->run({{"command", "echo ran"},
                                   {"root", true},
                                   {"tty", tty},
                                   {"yield_ms", 0}},
                                  context);
    CHECK(!refused.Ok());
    CHECK(refused.output.find("ran") == std::string::npos);
    CHECK(refused.output.find("wrong") == std::string::npos);
    CHECK(refused.hint.find("sudo rejected the password") != std::string::npos);
  }
  typed.clear();
  CHECK(run->run({{"command", "true"}, {"root", true}}, context)
            .output.find("declined") != std::string::npos);
  // Asked for each run but the one whose sudo asks for nothing.
  CHECK(asked == 5);
  // Its own sudo, wherever bash meets it, points at root where root is
  // offered, and is left alone where it is not.
  for (const char* command : {"sudo apt update", "cd . && sudo make install",
                              "echo \"$(sudo id)\"", "bash -c 'sudo id'"}) {
    ToolResult refused =
        run->run({{"command", command}, {"yield_ms", 0}}, context);
    CHECK(refused.output.find("use run root=true") != std::string::npos);
  }
  std::vector<Tool> headless = BuiltinTools(processes);
  CHECK(FindTool(headless, "run")
            ->run({{"command", "SUDO_OPEN=1 sudo -- echo plain"},
                   {"yield_ms", 0}},
                  context)
            .output.find("plain") != std::string::npos);
  CHECK(RequiredApproval(*run, {{"command", "ls"}, {"root", true}}) ==
        ApprovalClass::kMandatoryHuman);
  CHECK(run->validate({{"command", "ls"}, {"host", "a@b"}}).has_value());
  CHECK(
      run->validate({{"command", "ls"}, {"root", true}, {"host", "-oProxy=x"}})
          .has_value());
  CHECK(run->validate({{"command", "ls"}, {"root", true}, {"detach", true}})
            .has_value());
  CHECK(!run->validate({{"command", "ls"}, {"root", true}, {"host", "a@b"}}));
  // Every optional argument filled in, as some models send them: an empty
  // host is no host, and a short yield is raised to the shortest one.
  CHECK(!run->validate({{"command", "ls"},
                        {"root", false},
                        {"host", ""},
                        {"detach", true},
                        {"yield_ms", 1}}));
  std::filesystem::remove_all(bin);
}

TEST_CASE(TestActivityStateGraph) {
  ActivitySession session;
  {
    std::lock_guard<std::mutex> lock(session.mutex);
    CHECK(TransitionActivityLocked(session, ActivityState::kRunning));
    CHECK(!TransitionActivityLocked(session, ActivityState::kDrained));
    CHECK(session.state == ActivityState::kRunning);
    CHECK(TransitionActivityLocked(session, ActivityState::kExited));
    CHECK(TransitionActivityLocked(session, ActivityState::kDrained));
    CHECK(TransitionActivityLocked(session, ActivityState::kDelivered));
    CHECK(!TransitionActivityLocked(session, ActivityState::kStopped));
  }

  auto stopped = std::make_shared<ActivitySession>();
  {
    std::lock_guard<std::mutex> stopped_lock(stopped->mutex);
    CHECK(TransitionActivityLocked(*stopped, ActivityState::kRunning));
    CHECK(TransitionActivityLocked(*stopped, ActivityState::kStopped));
    CHECK(!TransitionActivityLocked(*stopped, ActivityState::kDelivered));
  }
  ActivitySupervisor supervisor;
  CHECK(supervisor.TryAdd({.pid = 899990, .cmd = "stopped", .session = stopped},
                          1));
  int64_t id = ActivityId(supervisor.Snapshot().front());
  std::optional<Activity> job = supervisor.Take(id, /*retain=*/true);
  REQUIRE(job.has_value());
  CHECK(supervisor.Find(id).has_value());
  CHECK(supervisor.ActivityViews()[0]["status"] == "stopped");
  CHECK(CompletionNotes(supervisor).empty());
  // Rows carry the full command (bounded) beside the 160-char label, for the
  // activity popup once inspect can no longer reach a finished job.
  const std::string long_command(300, 'x');
  CHECK(supervisor.TryAdd(
      {.pid = 899991, .cmd = long_command, .session = stopped}, 4));
  json long_row;
  for (const json& row : supervisor.ActivityViews()) {
    if (row.value("command", "") == long_command) long_row = row;
  }
  CHECK(!long_row.is_null());
  CHECK(long_row.value("label", "").size() < long_command.size());
}

TEST_CASE(TestActivityWithoutAProcessIsNeverSignalled) {
  // -1 is every process this user may signal, 0 this process's own group.
  for (const pid_t leader : {-1, 0, 1}) {
    CHECK(!SignalProcessGroup(leader, 0));
    CHECK(!ProcessGroupAlive(leader));
  }
  ActivitySupervisor supervisor;
  auto session = std::make_shared<ActivitySession>();
  auto reservation = supervisor.ReserveActivity(4);
  REQUIRE(reservation.has_value());
  const std::optional<int64_t> id =
      reservation->Register({.cmd = "probe/job",
                             .kind = ActivityKind::kMcpTask,
                             .id = reservation->Id(),
                             .session = session,
                             .display_label = "probe/job"});
  REQUIRE(id.has_value());
  REQUIRE(supervisor.MoveForegroundToBackground(*id).has_value());
  CHECK(supervisor.ActivityViews()[0]["kind"] == "mcp_task");
  const ToolResult write =
      ToolActivityInput(supervisor, *id, "x", 0, ToolContext{});
  CHECK(!write.Ok() &&
        write.output.find("takes no input") != std::string::npos);
  const ToolResult stop = ToolActivityStop(supervisor, *id);
  CHECK(stop.Ok() && stop.output.find("asked the MCP server") == 0);
  {
    std::lock_guard lock(session->mutex);
    CHECK(session->stop_requested);
    CHECK(!ActivityTerminal(session->state));
  }
  // Shutdown leaves it to its poller and signals nothing.
  ActivityShutdownAll(supervisor);
  CHECK(!supervisor.Find(*id).has_value());
}

TEST_CASE(TestActivitySessions) {
  // Preserve producer failures through output filters in both pipes and PTYs.
  ActivitySupervisor pipeline;
  for (bool tty : {false, true}) {
    ShellCommandResult failed = RunShellCommand(
        pipeline, {},
        {.command = "sh -c 'echo failed; exit 7' | tail -n 1", .tty = tty});
    CHECK(failed.result.error == ToolErrorCode::kProcessFailed);
    // The exit is a fact; the model still reads it, a person does not.
    CHECK(failed.result.facts.exit && failed.result.facts.exit->code == 7);
    CHECK(failed.result.hint.find("exit code 7") != std::string::npos);
    CHECK(failed.result.output.find("exit code") == std::string::npos);
    CHECK(failed.wait_status.has_value());
  }
  // An explicitly requested POSIX shell retains its own semantics.
  CHECK(RunShellCommand(pipeline, {},
                        {.command = "false | cat", .shell = "/bin/sh"})
            .result.Ok());
  CHECK(RunShellCommand(pipeline, {}, {.command = "printf 'FAIL (expected)'"})
            .result.Ok());
  CHECK(RunShellCommand(pipeline, {}, {.command = "false | cat; test $? -ne 0"})
            .result.Ok());
  ShellCommandResult background =
      RunShellCommand(pipeline, {},
                      {.command = "sleep 0.1; sh -c 'exit 7' | cat",
                       .background = true,
                       .immediate = true});
  CHECK(background.result.Ok());
  const auto pipeline_jobs = pipeline.Snapshot();
  CHECK(!pipeline_jobs.empty());
  if (!pipeline_jobs.empty()) {
    ToolResult completed =
        ToolActivityWait(pipeline, {ActivityId(pipeline_jobs.back())}, "all",
                         BudgetMs(2000), {});
    CHECK(ModelText(completed).find("exit code 7") != std::string::npos);
    CHECK(completed.facts.exit && completed.facts.exit->code == 7);
  }

  ToolContext context{std::chrono::steady_clock::now() +
                      std::chrono::seconds(10)};
  ActivitySupervisor automatic_yield;
  std::vector<Tool> yield_tools = BuiltinTools(automatic_yield);
  const Tool* public_run = FindTool(yield_tools, "run");
  CHECK(public_run != nullptr);
  if (public_run) {
    ToolResult yielded = public_run->run(
        {{"command", "sleep 60"}, {"yield_ms", kMinYieldMs}}, context);
    CHECK(yielded.Ok());
    CHECK(yielded.hint.starts_with(kRunningActivityMarker));
    CHECK(!yielded.output.starts_with(kRunningActivityMarker));
    for (const Activity& job : automatic_yield.Snapshot()) {
      CHECK_OK(ToolActivityStop(automatic_yield, ActivityId(job)));
    }
  }

  ActivitySupervisor pty_processes;
  ShellCommandResult started = RunShellCommand(
      pty_processes, context,
      {.command = "read value; "
                  "if [ -t 0 ]; then echo tty=yes; else echo tty=no; fi; "
                  "echo got:$value",
       .background = false,
       .tty = true,
       .yield_ms = 250});
  CHECK(started.result.Ok());
  std::vector<Activity> pty_jobs = pty_processes.Snapshot();
  CHECK(pty_jobs.size() == 1);
  if (!pty_jobs.empty()) {
    int64_t id = ActivityId(pty_jobs[0]);
    CHECK(id != pty_jobs[0].pid);
    std::vector<Tool> pty_tools = BuiltinTools(pty_processes);
    const Tool* activity = FindTool(pty_tools, "activity");
    CHECK(activity != nullptr);
    // The child cannot emit output until write releases its initial read.
    ToolResult initial =
        activity ? activity->run({{"operation", "poll"}, {"id", id}}, context)
                 : ToolFailure(ToolErrorCode::kInternal, "missing activity");
    CHECK(initial.output.find("(no new output)") != std::string::npos);
    CHECK(initial.facts.no_change);
    CHECK(activity && activity
                          ->run({{"operation", "resize"},
                                 {"id", id},
                                 {"rows", 30},
                                 {"cols", 100},
                                 {"wait_ms", 0}},
                                context)
                          .Ok());
    ToolResult input =
        activity ? activity->run({{"operation", "write"},
                                  {"id", id},
                                  {"chars", "hello\n"},
                                  {"wait_ms", BudgetMs(2000)}},
                                 context)
                 : ToolFailure(ToolErrorCode::kInternal, "missing activity");
    CHECK(input.Ok());
    ToolResult completed =
        ToolActivityWait(pty_processes, {id}, "all", BudgetMs(2000), context);
    CHECK(completed.Ok());
    // write may return as soon as the PTY echoes input; the command's response
    // can arrive in the following wait result.
    CHECK((input.output + completed.output).find("tty=yes") !=
          std::string::npos);
    CHECK((input.output + completed.output).find("got:hello") !=
          std::string::npos);
    CHECK(ModelText(completed).find("exit code 0") != std::string::npos);
  }

  // A persisted PID must never authorize signalling a different process that
  // later acquired the same id: stop cleans the metadata without killing it.
  CHECK(!ProcessIdentity(getpid()).empty());
  CHECK(ProcessIdentity(pid_t{99999999}).empty());
  TestWorkspace detached_workspace("detached-identity");
  ActivitySupervisor detached_launcher;
  ShellCommandResult detached = RunShellCommand(
      detached_launcher, context,
      {.command = "sleep 20", .detach = true, .immediate = true});
  CHECK(detached.result.Ok());
  std::vector<Activity> detached_jobs = detached_launcher.Snapshot();
  CHECK(detached_jobs.size() == 1);
  if (!detached_jobs.empty()) {
    pid_t pid = detached_jobs.front().pid;
    std::optional<Activity> released = detached_launcher.Take(pid);
    CHECK(released.has_value());
    // The log lives under the records directory, not in it: sandboxed commands
    // may write the log subdirectory, and a record there would be forgeable.
    CHECK(std::filesystem::path(detached_jobs.front().log).parent_path() ==
          std::filesystem::path(UagentDir(kTerminalLogsDir)));
    std::string record_path = DetachedRecordPath(pid);
    CHECK(std::filesystem::path(record_path).parent_path() ==
          std::filesystem::path(UagentDir(kTerminalsDir)));
    std::ifstream input(record_path);
    json record = json::parse(input, nullptr, false);
    CHECK(record.is_object());
    record["process_identity"] = "not-the-live-process";
    input.close();
    std::ofstream output(record_path, std::ios::trunc);
    output << JsonDump(record, 2) << '\n';
    output.close();

    ActivitySupervisor detached_reader;
    ToolResult poll = ToolActivityOutput(detached_reader, pid);
    CHECK(poll.Ok());
    CHECK(poll.activity_terminal);
    CHECK(poll.hint.starts_with("[exited · activity "));
    ToolResult stopped = ToolActivityStop(detached_reader, pid);
    CHECK(stopped.Ok());
    CHECK(stopped.output.find("already exited") != std::string::npos);
    CHECK(ProcessGroupAlive(pid));
    CHECK(!std::filesystem::exists(record_path));
    KillProcess(pid);
  }
}

TEST_CASE(TestActivityDescriptorAndInputPolicy) {
  ToolContext context{std::chrono::steady_clock::now() +
                      std::chrono::seconds(10)};

  // Descriptor ownership is a type, but only a count proves it: if a log, an
  // output end or a PTY's input end outlives its activity, this grows.
  {
    ActivitySupervisor leak_check;
    auto open_descriptors = [] {
      size_t count = 0;
      std::error_code ec;
      for (const auto& entry :
           std::filesystem::directory_iterator("/dev/fd", ec)) {
        (void)entry;
        ++count;
      }
      return count;
    };
    // One warm-up pair: the supervisor's I/O thread and wake pipe are created
    // on first use and are not per-activity.
    for (bool tty : {false, true}) {
      (void)RunShellCommand(leak_check, context,
                            {.command = "printf x", .tty = tty});
    }
    const size_t settled = open_descriptors();
    for (int index = 0; index < 6; ++index) {
      for (bool tty : {false, true}) {
        CHECK(RunShellCommand(leak_check, context,
                              {.command = "printf x", .tty = tty})
                  .result.Ok());
      }
    }
    // Retained activities keep their transcript, never their descriptors. The
    // supervisor closes them as it reaps, so the count is given time to settle.
    CHECK(WaitUntil([&] { return open_descriptors() <= settled + 2; },
                    BudgetMs(5000)));
  }

  ActivitySupervisor non_tty;
  CHECK(RunShellCommand(
            non_tty, context,
            {.command = "sleep 10", .background = true, .immediate = true})
            .result.Ok());
  std::vector<Activity> pipe_jobs = non_tty.Snapshot();
  CHECK(pipe_jobs.size() == 1);
  if (!pipe_jobs.empty()) {
    int64_t id = ActivityId(pipe_jobs[0]);
    ToolResult rejected = ToolActivityInput(non_tty, id, "hello\n", 0, context);
    CHECK(!rejected.Ok());
    CHECK(rejected.error == ToolErrorCode::kUnavailable);
    CHECK(rejected.output.find("does not accept input") != std::string::npos);
    CHECK(rejected.output.find("tty=true") != std::string::npos);
    ToolResult no_pty = ToolActivityInput(non_tty, id, "", 0, context, 30, 100);
    CHECK(!no_pty.Ok());
    CHECK(no_pty.error == ToolErrorCode::kUnavailable);
    CHECK(no_pty.output.find("has no PTY to resize") != std::string::npos);
    ToolResult bad_dimensions =
        ToolActivityInput(non_tty, id, "", 0, context, 0, 100);
    CHECK(!bad_dimensions.Ok());
    CHECK(bad_dimensions.error == ToolErrorCode::kInvalidArguments);
    CHECK(bad_dimensions.output.find("1..1000") != std::string::npos);
    CHECK(ToolActivityInput(non_tty, id, "\x03", 0, context).Ok());
    (void)ToolActivityWait(non_tty, {id}, "all", 2000, context);
  }
}

TEST_CASE(TestActivityWaitAndDelivery) {
  ToolContext context{std::chrono::steady_clock::now() +
                      std::chrono::seconds(10)};

  // A wait the turn deadline cuts short has to say so, or it reads as though
  // the requested wait elapsed. The tool declares timeout_s 0, so an explicit
  // WithTimeout stands in for the turn's deadline.
  ActivitySupervisor capped_wait;
  CHECK(RunShellCommand(
            capped_wait, context,
            {.command = "sleep 10", .background = true, .immediate = true})
            .result.Ok());
  std::vector<Activity> capped_jobs = capped_wait.Snapshot();
  CHECK(capped_jobs.size() == 1);
  if (!capped_jobs.empty()) {
    int64_t id = ActivityId(capped_jobs[0]);
    ToolResult capped = ToolActivityWait(capped_wait, {id}, "all", 300000,
                                         context.WithTimeout(1));
    CHECK(capped.Ok());
    CHECK(capped.hint.find("requested, capped by the turn deadline") !=
          std::string::npos);
    CHECK(capped.hint.find("call again to keep waiting") != std::string::npos);
    CHECK(capped.facts.no_change);
    // Reaching wait_ms on its own is a different fact and must not blame the
    // deadline, or the caller learns to ignore the distinction.
    ToolResult plain = ToolActivityWait(capped_wait, {id}, "all", 300, context);
    CHECK(plain.Ok());
    CHECK(plain.hint.find("[waited ") != std::string::npos);
    CHECK(plain.hint.find("capped by") == std::string::npos);
  }

  ActivitySupervisor closed_input;
  auto closed_session = std::make_shared<ActivitySession>();
  closed_session->tty = true;
  CHECK(closed_input.TryAdd(
      {.pid = 899998, .cmd = "closed input", .session = closed_session}, 1));
  std::vector<Activity> closed_jobs = closed_input.Snapshot();
  CHECK(closed_jobs.size() == 1);
  if (!closed_jobs.empty()) {
    int64_t id = ActivityId(closed_jobs[0]);
    ToolResult closed =
        ToolActivityInput(closed_input, id, "hello", 0, context);
    CHECK(!closed.Ok());
    CHECK(closed.error == ToolErrorCode::kUnavailable);
    CHECK(closed.output.find("input is closed") != std::string::npos);
    CHECK(closed_input.Take(id).has_value());
  }

  ActivitySupervisor invalid_pty;
  auto invalid_pty_session = std::make_shared<ActivitySession>();
  invalid_pty_session->tty = true;
  invalid_pty_session->input_fd.Reset(open("/dev/null", O_RDWR));
  CHECK(invalid_pty_session->input_fd.Valid());
  CHECK(invalid_pty.TryAdd(
      {.pid = 899997, .cmd = "invalid PTY", .session = invalid_pty_session},
      1));
  std::vector<Activity> invalid_pty_jobs = invalid_pty.Snapshot();
  CHECK(invalid_pty_jobs.size() == 1);
  if (!invalid_pty_jobs.empty()) {
    int64_t id = ActivityId(invalid_pty_jobs[0]);
    ToolResult failed_resize =
        ToolActivityInput(invalid_pty, id, "", 0, context, 30, 100);
    CHECK(!failed_resize.Ok());
    CHECK(failed_resize.error == ToolErrorCode::kProcessFailed);
    CHECK(failed_resize.output.find("could not resize activity " +
                                    std::to_string(id)) != std::string::npos);
    CHECK(failed_resize.output.find(" PTY: ") != std::string::npos);
    CHECK(invalid_pty.Take(id).has_value());
  }

  ActivitySupervisor steering_wait;
  CHECK(RunShellCommand(
            steering_wait, context,
            {.command = "sleep 60", .background = true, .immediate = true})
            .result.Ok());
  std::vector<Activity> steering_jobs = steering_wait.Snapshot();
  CHECK(steering_jobs.size() == 1);
  if (!steering_jobs.empty()) {
    std::thread interrupt([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      SteeringState().Request();
      steering_wait.Wake();
    });
    auto started_wait = std::chrono::steady_clock::now();
    ToolResult interrupted = ToolActivityWait(
        steering_wait, {ActivityId(steering_jobs[0])}, "all", 5000, context);
    auto wait_time = std::chrono::steady_clock::now() - started_wait;
    interrupt.join();
    CHECK(!interrupted.Ok());
    CHECK(interrupted.output.find("wait cancelled") != std::string::npos);
    CHECK(wait_time < std::chrono::milliseconds(500));
    CHECK(SteeringState().Take());
    CHECK_OK(ToolActivityStop(steering_wait, ActivityId(steering_jobs[0])));
  }

  ActivitySupervisor steering_yield;
  CHECK(RunShellCommand(
            steering_yield, context,
            {.command = "sleep 60", .background = true, .immediate = true})
            .result.Ok());
  std::vector<Activity> steering_yield_jobs = steering_yield.Snapshot();
  CHECK(steering_yield_jobs.size() == 1);
  if (!steering_yield_jobs.empty()) {
    int64_t id = ActivityId(steering_yield_jobs[0]);
    ToolResult yielded_output;
    std::thread output_waiter([&] {
      yielded_output =
          ToolActivityOutput(steering_yield, id, 5000, {}, context);
    });
    SteeringState().Queue("inspect output");
    steering_yield.Wake();
    output_waiter.join();
    CHECK(yielded_output.Ok());
    CHECK(yielded_output.hint.find("wait yielded for queued steering") !=
          std::string::npos);
    CHECK(steering_yield.IsLive(id));
    CHECK(ProcessGroupAlive(steering_yield_jobs[0].pid));
    std::vector<Steering::Message> queued = SteeringState().TakeMessages();
    CHECK(queued.size() == 1 && queued[0].text == "inspect output");
    CHECK_OK(ToolActivityStop(steering_yield, id));
  }

  ActivitySupervisor no_duplicate_completion;
  ShellCommandResult yielded_once =
      RunShellCommand(no_duplicate_completion, context,
                      {.command = "printf once; sleep 0.5", .yield_ms = 250});
  const bool yielded_once_output =
      yielded_once.result.output.find("once") != std::string::npos;
  std::vector<Activity> once_jobs = no_duplicate_completion.Snapshot();
  CHECK(once_jobs.size() == 1);
  if (!once_jobs.empty()) {
    ToolResult final =
        ToolActivityWait(no_duplicate_completion, {ActivityId(once_jobs[0])},
                         "all", BudgetMs(2000), context);
    CHECK(final.Ok());
    const bool final_once_output =
        final.output.find("once") != std::string::npos;
    // Scheduling may put the first read on either side of the yield deadline.
    // Whichever call receives the bytes owns them; completion must not replay
    // them or lose them.
    CHECK(yielded_once_output != final_once_output);
    if (yielded_once_output) {
      CHECK(final.output.find("(no new output)") != std::string::npos);
    }
  }

  {
    ActivitySupervisor bounded_completion;
    // A finished command's output is cut at the tool result size.
    ScopedEnv scoped_result_cap("UAGENT_TOOL_RESULT_CHARS", "3000");
    Gate gate;
    CHECK(RunShellCommand(bounded_completion, context,
                          {.command = gate.Hold("printf '%7000s' x"),
                           .background = true,
                           .immediate = true})
              .result.Ok());
    gate.Open();
    std::vector<Activity> bounded_jobs = bounded_completion.Snapshot();
    CHECK(bounded_jobs.size() == 1);
    if (!bounded_jobs.empty()) {
      WaitForActivityDrain(bounded_completion, bounded_jobs[0]);
    }
    std::vector<std::string> bounded_notes =
        CompletionNotes(bounded_completion);
    CHECK(bounded_notes.size() == 1);
    CHECK(!bounded_notes.empty() && bounded_notes[0].size() < 3500);
    CHECK(!bounded_notes.empty() &&
          bounded_notes[0].find("bytes omitted") != std::string::npos);
    if (!bounded_jobs.empty()) {
      ToolResult replay =
          ToolActivityOutput(bounded_completion, ActivityId(bounded_jobs[0]), 0,
                             {}, context, 8000);
      CHECK(replay.hint.find("complete transcript replay") !=
            std::string::npos);
    }
  }

  ActivitySupervisor incremental;
  Gate incremental_gate;
  CHECK(RunShellCommand(
            incremental, context,
            {.command = incremental_gate.Hold(
                 "printf 'Server '; sleep 0.1; printf ready; sleep 0.1; "
                 "printf done"),
             .background = true,
             .immediate = true})
            .result.Ok());
  incremental_gate.Open();
  std::vector<Activity> incremental_jobs = incremental.Snapshot();
  CHECK(incremental_jobs.size() == 1);
  if (!incremental_jobs.empty()) {
    int64_t id = ActivityId(incremental_jobs[0]);
    ToolResult marker =
        ToolActivityOutput(incremental, id, 2000, "Server ready", context);
    CHECK(marker.Ok());
    CHECK(marker.output.find("Server ready") != std::string::npos);
    ToolResult no_duplicate = ToolActivityOutput(incremental, id);
    CHECK(no_duplicate.output.find("Server ready") == std::string::npos);
    CHECK(no_duplicate.facts.no_change);
    ToolResult final =
        ToolActivityWait(incremental, {id}, "all", BudgetMs(2000), context);
    CHECK(final.Ok());
    CHECK(final.output.find("done") != std::string::npos);
  }

  // The race is created by the foreground handoff below, not by the command's
  // own duration, so the command stays as short as the shell allows.
  for (int iteration = 0; iteration < 50; ++iteration) {
    ActivitySupervisor race;
    ShellCommandResult result;
    std::thread command([&] {
      result = RunShellCommand(race, context, {.command = "printf race"});
    });
    (void)race.WaitForForeground(
        1, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    (void)race.RequestForegroundBackground();
    command.join();
    CHECK(!race.WaitForForeground(1, std::chrono::steady_clock::now()));
    CHECK(result.result.Ok());
    for (const Activity& job : race.Snapshot()) {
      (void)ToolActivityWait(race, {ActivityId(job)}, "all", 1000, context);
    }
  }

  ActivitySupervisor delivery_race;
  Gate delivery_gate;
  CHECK(
      RunShellCommand(delivery_race, context,
                      {.command = delivery_gate.Hold("printf \"$RACE_VALUE\""),
                       .background = true,
                       .immediate = true,
                       .environment = {{"RACE_VALUE", "delivery-token"}}})
          .result.Ok());
  delivery_gate.Open();
  std::vector<Activity> delivery_jobs = delivery_race.Snapshot();
  CHECK(delivery_jobs.size() == 1);
  if (!delivery_jobs.empty()) {
    int64_t id = ActivityId(delivery_jobs[0]);
    CHECK(WaitForActivityDrain(delivery_race, delivery_jobs[0]));
    ToolResult explicit_wait;
    std::vector<std::string> automatic;
    std::atomic<bool> start{false};
    std::thread waiter([&] {
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      explicit_wait =
          ToolActivityWait(delivery_race, {id}, "all", 1000, context);
    });
    std::thread drainer([&] {
      while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
      automatic = CompletionNotes(delivery_race);
    });
    start.store(true, std::memory_order_release);
    waiter.join();
    drainer.join();
    std::string delivered = explicit_wait.output;
    for (const std::string& note : automatic) delivered += note;
    size_t first = delivered.find("delivery-token");
    CHECK(first != std::string::npos);
    CHECK(delivered.find("delivery-token", first + 1) == std::string::npos);
  }

  ActivitySupervisor parallel_handoff;
  std::array<ShellCommandResult, 3> parallel_results;
  std::array<std::thread, 3> parallel_threads;
  for (size_t index = 0; index < parallel_threads.size(); ++index) {
    parallel_threads[index] = std::thread([&, index] {
      parallel_results[index] = RunShellCommand(
          parallel_handoff, context,
          // Long enough to still be running when it is stopped below.
          {.command = "sleep 60; printf parallel-" + std::to_string(index)});
    });
  }
  CHECK(parallel_handoff.WaitForForeground(
      3, std::chrono::steady_clock::now() + std::chrono::seconds(2)));
  CHECK(parallel_handoff.RequestForegroundBackground());
  for (std::thread& thread : parallel_threads) thread.join();
  CHECK(
      !parallel_handoff.WaitForForeground(1, std::chrono::steady_clock::now()));
  CHECK(parallel_handoff.Snapshot().size() == 3);
  for (const Activity& job : parallel_handoff.Snapshot()) {
    CHECK_OK(ToolActivityStop(parallel_handoff, ActivityId(job)));
  }

  ActivitySupervisor handoff;
  ShellCommandResult handoff_result;
  std::thread foreground([&] {
    handoff_result = RunShellCommand(handoff, context, {.command = "sleep 10"});
  });
  CHECK(handoff.WaitForForeground(
      1, std::chrono::steady_clock::now() + std::chrono::seconds(2)));
  CHECK(handoff.RequestForegroundBackground());
  foreground.join();
  CHECK(handoff_result.result.Ok());
  CHECK(handoff_result.result.hint.find("moved to background") !=
        std::string::npos);
  std::vector<Activity> handed_off = handoff.Snapshot();
  CHECK(handed_off.size() == 1);
  if (!handed_off.empty()) {
    CHECK(ProcessGroupAlive(handed_off[0].pid));
    CHECK_OK(ToolActivityStop(handoff, ActivityId(handed_off[0])));
  }
}

TEST_CASE(TestDetachedActivityOwnership) {
  ToolContext context{std::chrono::steady_clock::now() +
                      std::chrono::seconds(10)};
  TestWorkspace workspace("detached-ownership");

  // A detached leader may already have been reaped by another lifecycle owner
  // when completion observes it: ECHILD plus a dead process group is still a
  // completed activity.
  ActivitySupervisor reaped_completion;
  ShellCommandResult detached = RunShellCommand(
      reaped_completion, context,
      {.command = "printf reaped-detached", .detach = true, .immediate = true});
  CHECK(detached.result.Ok());
  std::vector<Activity> detached_jobs = reaped_completion.Snapshot();
  CHECK(detached_jobs.size() == 1);
  if (!detached_jobs.empty()) {
    const Activity& job = detached_jobs.front();
    int status = 0;
    CHECK(WaitPid(job.pid, &status) == job.pid);
    CHECK(
        WaitUntil([&] { return !ProcessGroupAlive(job.pid); }, BudgetMs(1000)));
    errno = 0;
    CHECK(WaitPid(job.pid, &status) < 0);
    CHECK(errno == ECHILD);

    std::vector<std::string> completed = CompletionNotes(reaped_completion);
    CHECK(completed.size() == 1);
    CHECK(!completed.empty() &&
          completed.front().find("reaped-detached") != std::string::npos);
    CHECK(!reaped_completion.Find(job.pid).has_value());
    CHECK(!std::filesystem::exists(DetachedRecordPath(job.pid)));
    CHECK(!std::filesystem::exists(job.log));
  }

  // A detached command gives out its id, and a wait that names it waits for
  // it; a wait for everything does not, since it may never end.
  ActivitySupervisor detached_wait;
  Gate detached_gate;
  CHECK(RunShellCommand(detached_wait, context,
                        {.command = detached_gate.Hold("printf waited-for"),
                         .detach = true,
                         .immediate = true})
            .result.Ok());
  std::vector<Activity> waited_jobs = detached_wait.Snapshot();
  CHECK(waited_jobs.size() == 1);
  if (!waited_jobs.empty()) {
    CHECK(ToolActivityWait(detached_wait, {}, "all", 0, context)
              .output.find("no waitable activities") != std::string::npos);
    detached_gate.Open();
    ToolResult waited =
        ToolActivityWait(detached_wait, {ActivityId(waited_jobs[0])}, "all",
                         BudgetMs(5000), context);
    CHECK_OK(waited);
    CHECK(ModelText(waited).find("waited-for") != std::string::npos);
  }

  // A detached command that fails while something it started lives on is
  // reported as failed when the last of it is gone, not as the success a
  // process with no child left to ask would pass for.
  ActivitySupervisor detached_failure;
  // The log pump is this executable, and the pipe's last failure is the
  // command's: a stand-in that succeeds lets its status through. A copy:
  // SetExecutablePath replaces the string ExecutablePath refers to.
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  const std::string executable = ExecutablePath();
  SetExecutablePath("/usr/bin/true");
  CHECK(
      RunShellCommand(
          detached_failure, context,
          {.command = "sleep 0.5 & exit 7", .detach = true, .immediate = true})
          .result.Ok());
  SetExecutablePath(executable);
  std::vector<Activity> failed_jobs = detached_failure.Snapshot();
  CHECK(failed_jobs.size() == 1);
  if (!failed_jobs.empty()) {
    ToolResult failed =
        ToolActivityWait(detached_failure, {ActivityId(failed_jobs[0])}, "all",
                         BudgetMs(5000), context);
    CHECK(ModelText(failed).find("exit code 7") != std::string::npos);
  }

  // Stopping an ordinary supervised job owns that job's log, but not a
  // detached record that happens to use the same process id. Such a record can
  // survive PID reuse and must only be unlinked for detached activities.
  ActivitySupervisor background_stop;
  CHECK(RunShellCommand(
            background_stop, context,
            {.command = "sleep 20", .background = true, .immediate = true})
            .result.Ok());
  std::vector<Activity> background_activities = background_stop.Snapshot();
  CHECK(background_activities.size() == 1);
  if (!background_activities.empty()) {
    const Activity& job = background_activities.front();
    std::string sentinel_log =
        (workspace.root / "detached-sentinel.log").string();
    {
      std::ofstream output(sentinel_log);
      output << "detached sentinel\n";
    }
    CHECK(SaveDetachedRecord(job.pid, sentinel_log, "detached sentinel").Ok());
    std::string record_path = DetachedRecordPath(job.pid);
    CHECK(std::filesystem::exists(record_path));

    ToolResult stopped = ToolActivityStop(background_stop, ActivityId(job));
    CHECK(stopped.Ok());
    CHECK(std::filesystem::exists(record_path));
    CHECK(std::filesystem::exists(sentinel_log));

    unlink(record_path.c_str());
    RemoveLog(sentinel_log);
  }

  {
    // Detached terminals outlive the session, so the pool bounds them too.
    ActivitySupervisor detached_pool;
    for (pid_t pid = 999811; pid < 999811 + MaxActivities(); ++pid) {
      CHECK(detached_pool.TryAdd(
          {.pid = pid, .cmd = "held", .kind = ActivityKind::kDetached},
          MaxActivities()));
    }
    CHECK(!detached_pool.TryAdd(
        {.pid = 999831, .cmd = "overflow", .kind = ActivityKind::kDetached},
        MaxActivities()));
    ShellCommandResult refused_detach = RunShellCommand(
        detached_pool, context,
        {.command = "sleep 21", .detach = true, .immediate = true});
    CHECK(!refused_detach.result.Ok());
    CHECK(refused_detach.result.output.find("activity limit reached (8)") !=
          std::string::npos);
    CHECK(!FindRunningDetachedActivity("sleep 21").has_value());
    // The record is written before the pool decides, so the refusal has to
    // take it back out: a stale record aims a later stop at whatever inherits
    // the reaped pid.
    CHECK(DetachedRecords().empty());
    (void)detached_pool.TakeAllForShutdown();

    // activities.maxConcurrent is read at every spawn: a lowered cap refuses
    // the next command.
    ScopedEnv cap("UAGENT_MAX_ACTIVITIES", "3");
    CHECK(MaxActivities() == 3);
    ActivitySupervisor lowered;
    for (pid_t pid = 999841; pid < 999844; ++pid) {
      CHECK(lowered.TryAdd({.pid = pid, .cmd = "held"}, MaxActivities()));
    }
    ShellCommandResult over_cap = RunShellCommand(
        lowered, context, {.command = "echo over-cap", .immediate = true});
    CHECK(!over_cap.result.Ok());
    CHECK(!over_cap.launched);
    CHECK(over_cap.result.output.find("activity limit reached (3)") !=
          std::string::npos);
    (void)lowered.TakeAllForShutdown();
  }
}

// A killed command's grandchildren become zombies of whoever adopts them. An
// adopter that reaps late (a container's init, a CI agent) must not make the
// stop fail: nothing in such a group can run any more.
TEST_CASE(TestAGroupOfOnlyZombiesIsFinished) {
  // A process name may hold parentheses and newlines; the fields follow the
  // last ')'. A record that does not fit says nothing.
  std::optional<ProcStat> plain = ParseProcStat("12 (sleep) Z 1 34 34 0\n");
  CHECK(plain && plain->state == 'Z' && plain->group == 34);
  std::optional<ProcStat> odd =
      ParseProcStat("12 (a) S 9 9\n(b) c) R 1 77 77 0\n");
  CHECK(odd && odd->state == 'R' && odd->group == 77);
  CHECK(!ParseProcStat(""));
  CHECK(!ParseProcStat("12 sleep Z 1 34"));
  CHECK(!ParseProcStat("12 (sleep) Z 1"));
  CHECK(!ParseProcStat("12 (sleep) Z x y"));
  CHECK(!ParseProcStat("12 (sleep) Z 1 -3"));
  // Kernel threads belong to group 0.
  std::optional<ProcStat> kernel = ParseProcStat("2 (kthreadd) S 0 0 0 0");
  CHECK(kernel && kernel->group == 0);

  // Only a /proc that lists everything may be believed about a group.
  auto mount = [](const std::string& options) {
    return "20 1 0:5 / /sys rw - sysfs sysfs rw\n"
           "21 1 0:20 / /proc rw,nosuid shared:5 - proc proc " +
           options + "\n22 1 0:21 / /dev rw - tmpfs tmpfs rw\n";
  };
  CHECK(ProcMountShowsEveryProcess(mount("rw")));
  CHECK(ProcMountShowsEveryProcess(mount("rw,hidepid=0,gid=5")));
  CHECK(ProcMountShowsEveryProcess(mount("rw,hidepid=off")));
  for (const char* hiding :
       {"rw,hidepid=1", "rw,hidepid=2", "rw,hidepid=4", "rw,hidepid=invisible",
        "rw,hidepid=noaccess", "rw,hidepid=ptraceable", "rw,subset=pid"}) {
    CHECK(!ProcMountShowsEveryProcess(mount(hiding)));
  }
  CHECK(!ProcMountShowsEveryProcess(""));
  CHECK(!ProcMountShowsEveryProcess("20 1 0:5 / /sys rw - sysfs sysfs rw\n"));
  // The mount in effect is the last one.
  CHECK(!ProcMountShowsEveryProcess(
      mount("rw") + "30 1 0:30 / /proc rw - proc proc rw,hidepid=2\n"));
  CHECK(ProcMountShowsEveryProcess(mount("rw,hidepid=2") +
                                   "30 1 0:30 / /proc rw - proc proc rw\n"));

  pid_t leader = fork();
  if (leader == 0) {
    pause();
    _exit(0);
  }
  CHECK(leader > 0);
  CHECK(setpgid(leader, leader) == 0);
  // This process is the zombie's parent and never waits for it, as a slow
  // adopter would not.
  pid_t zombie = fork();
  if (zombie == 0) _exit(setpgid(0, leader) == 0 ? 0 : 1);
  CHECK(zombie > 0);
  siginfo_t info{};
  CHECK(waitid(P_PID, static_cast<id_t>(zombie), &info, WEXITED | WNOWAIT) ==
        0);
  CHECK(info.si_status == 0);
  CHECK(ProcessGroupAlive(leader));
  CHECK(kill(leader, SIGKILL) == 0);
  int status = 0;
  CHECK(WaitPid(leader, &status) == leader);
  CHECK(!ProcessGroupAlive(leader));
  CHECK(WaitPid(zombie, &status) == zombie);
}

TEST_CASE(TestThreadWorktreesGoOnlyWhenNothingIsLost) {
  TestWorkspace workspace("thread-worktree");
  const std::string project = CanonicalCwd();
  auto git = [](const std::string& dir, std::vector<std::string> args) {
    args.insert(args.begin(), {"git", "-C", dir, "-c", "user.email=t@t", "-c",
                               "user.name=t"});
    return CaptureProcess(args, 30).Ok();
  };
  REQUIRE(git(project, {"init", "-q"}));
  REQUIRE(git(project, {"commit", "-q", "--allow-empty", "-m", "base"}));
  const std::string tree = PlanLaunch(project, true, "thread-", "t1").cwd;
  CHECK(LaunchWorktree(tree) && !LaunchWorktree(project));
  REQUIRE(CreateWorktree(project, tree).empty());
  {
    std::ofstream(tree + "/work.txt") << "x";
  }
  CHECK(RemoveWorktree(tree).find("uncommitted") != std::string::npos);
  REQUIRE(git(tree, {"add", "work.txt"}));
  REQUIRE(git(tree, {"commit", "-q", "-m", "work"}));
  CHECK(RemoveWorktree(tree).find("no branch") != std::string::npos);
  REQUIRE(git(tree, {"branch", "keep"}));
  CHECK(RemoveWorktree(tree).empty());
  CHECK(!std::filesystem::exists(tree));
}

TEST_CASE(TestFolderOverviewText) {
  TestWorkspace workspace("folder-overview");
  const std::string folder = CanonicalCwd();
  const std::string text = FolderOverviewText(folder);
  CHECK(text.starts_with(folder + "\n0 conversations · 0 working\nSpent "));
  CHECK(text.find("changed 0 files today (+0 −0)") != std::string::npos);
  CHECK(text.ends_with("\nNothing needs you.\n"));
}

TEST_CASE(TestChildSessionsStayOutOfTheCatalogue) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("child-sessions");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  auto write = [&](const std::string& id, json extra) {
    extra["cwd"] = CanonicalCwd();
    WriteSessionFile(dir / (id + ".json"), extra);
  };
  write("ordinary", json::object());
  write("agent-aaaa1111",
        {{kSessionHeaderAgent,
          {{"parent", SessionIdFor((dir / "ordinary.json").string())}}}});
  auto ids = [](SessionScope scope) {
    std::vector<std::string> out;
    for (const SessionInfo& info : ListSessions(scope)) {
      out.push_back(fs::path(info.path).stem().string());
    }
    return out;
  };
  CHECK(ids(SessionScope::kWorkspace) == std::vector<std::string>{"ordinary"});
  auto all = ids(SessionScope::kAll);
  std::ranges::sort(all);
  CHECK(all == (std::vector<std::string>{"agent-aaaa1111", "ordinary"}));
  const std::string parent = (dir / "ordinary.json").string();
  const std::vector<SessionInfo> beside = SessionsBeside(parent);
  CHECK(beside.size() == 2);
  for (const SessionInfo& info : beside) {
    if (fs::path(info.path).stem() != "agent-aaaa1111") continue;
    CHECK(info.parent == SessionIdFor(parent));
    CHECK(AgentParentPath(info.path, info.parent) == parent);
  }
}

TEST_CASE(TestAFullCatalogueLeavesOutTheOldest) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("catalogue-cap");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  for (size_t i = 0; i < kMaxCatalogueEntries; ++i) {
    WriteSessionFile(dir / ("s" + std::to_string(i) + ".json"));
  }
  const fs::path oldest = WriteSessionFile(dir / "oldest.json");
  fs::last_write_time(oldest,
                      fs::file_time_type::clock::now() - std::chrono::hours(1));
  const std::vector<SessionInfo> listed = ListSessions(SessionScope::kAll);
  CHECK(listed.size() == kMaxCatalogueEntries);
  CHECK(std::ranges::none_of(listed, [&](const SessionInfo& info) {
    return info.path == oldest.string();
  }));
}

TEST_CASE(TestACancelledSearchStopsAtOnce) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("search-cancel");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  WriteSessionFile(dir / "one.json");
  const SessionSearchLimits limits{
      .sessions = 10, .hits = 10, .per_session = 1};
  const std::vector<SessionInfo> sessions = ListSessions(SessionScope::kAll);
  CHECK(JsonValue(SearchSessions(sessions, "one", limits), "scanned", 0) == 1);
  const json stopped =
      SearchSessions(sessions, "one", limits, [] { return true; });
  CHECK(JsonValue(stopped, "scanned", -1) == 0);
  CHECK(JsonValue(stopped, "truncated", false));
}

TEST_CASE(TestAFolderHoldsWhatWorksInItAndTheAgentsUnderIt) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("folder-sessions");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  auto write = [&](const std::string& name, const json& extra) {
    return WriteSessionFile(dir / (name + ".json"), extra);
  };
  // The id is the file's name: the folder it is kept in does not count.
  CHECK(SessionIdFor("/a/lead.json") == SessionIdFor("/b/lead.json"));
  CHECK(SessionIdFor("/a/lead.json") != SessionIdFor("/a/lead-copy.json"));
  const std::string lead = write("lead", json::object());
  const std::string agent =
      write("agent-00000000000000aa",
            {{"cwd", "/elsewhere"},
             {kSessionHeaderAgent, {{"parent", SessionIdFor(lead)}}}});
  write("remote", {{"host", "box"}});
  // A copy under another name is a conversation of its own; the agent stays
  // under the one it names.
  fs::copy_file(lead, dir / "lead-copy.json");
  auto names = [](const std::vector<SessionInfo>& sessions) {
    std::vector<std::string> out;
    out.reserve(sessions.size());
    for (const SessionInfo& info : sessions) {
      out.push_back(fs::path(info.path).stem().string());
    }
    std::ranges::sort(out);
    return out;
  };
  CHECK(names(SessionsIn("/project")) ==
        (std::vector<std::string>{"agent-00000000000000aa", "lead",
                                  "lead-copy"}));
  CHECK(names(SessionsIn("/project", "box")) ==
        std::vector<std::string>{"remote"});
  CHECK(names(SessionsIn("/elsewhere")).empty());
  CHECK(names(SessionsBeside((dir / "agent-00000000000000aa.json").string())) ==
        names(SessionsIn("/project")));
  for (const SessionInfo& info : SessionsIn("/project")) {
    if (fs::path(info.path).stem() == "agent-00000000000000aa") {
      CHECK(info.parent == SessionIdFor(lead));
    }
  }
  const auto nested = write(
      "nested", {{kSessionHeaderAgent, {{"parent", SessionIdFor(agent)}}}});
  const auto sibling = write(
      "sibling", {{kSessionHeaderAgent, {{"parent", SessionIdFor(lead)}}}});
  fs::last_write_time(sibling,
                      fs::last_write_time(agent) - std::chrono::seconds(1));
  const std::string tree = AgentTree(lead);
  CHECK(std::count(tree.begin(), tree.end(), '\n') == 3);
  CHECK(tree.starts_with(SessionIdFor(agent) + " "));
  const auto nested_row = tree.find("\n  " + SessionIdFor(nested) + " ");
  const auto sibling_row = tree.find("\n" + SessionIdFor(sibling) + " ");
  CHECK(nested_row < sibling_row && sibling_row != std::string::npos);
}

TEST_CASE(TestAParentChainThatLoopsEnds) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("parent-cycle");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  auto write = [&](const std::string& name, const std::string& parent) {
    return WriteSessionFile(dir / (name + ".json"),
                            {{kSessionHeaderAgent, {{"parent", parent}}}});
  };
  const std::string self =
      write("agent-self", SessionIdFor((dir / "agent-self.json").string()));
  const std::string one =
      write("agent-one", SessionIdFor((dir / "agent-two.json").string()));
  const std::string two = write("agent-two", SessionIdFor(one));
  CHECK(TopConversation(self).cwd == "/project");
  CHECK(TopConversation(one).cwd == "/project");
  CHECK(SessionsBeside(self).size() == 3);
  CHECK(SessionsIn("/project").size() == 3);
  CHECK(AgentTree(self) == "no agents\n");
  const std::string tree = AgentTree(one);
  CHECK(std::count(tree.begin(), tree.end(), '\n') == 1);
  CHECK(tree.starts_with(SessionIdFor(two) + " "));
}

TEST_CASE(TestAnAgentUnderAnUnreadableParentIsItsOwnTop) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("unreadable-parent");
  const fs::path dir = fs::path(UagentDir(kHistoryDir));
  fs::create_directories(dir);
  const std::string broken = (dir / "broken.json").string();
  std::ofstream(broken) << "{not a header\n{}\n";
  auto write = [&](const std::string& name, const std::string& parent) {
    return WriteSessionFile(dir / (name + ".json"),
                            {{kSessionHeaderAgent, {{"parent", parent}}}});
  };
  const std::string agent = write("agent-orphan", SessionIdFor(broken));
  const std::string child = write("agent-child", SessionIdFor(agent));
  CHECK(TopConversation(child).path == agent);
  CHECK(SessionsIn("/project").size() == 2);
  CHECK(SessionsBeside(agent).size() == 2);
  CHECK(SessionsBeside(child).size() == 2);
}

TEST_CASE(TestMailbox) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("mailbox");
  auto note = [](const std::string& from, const std::string& text) {
    Mail mail;
    mail.from = from;
    mail.to = "recipient";
    mail.body = {{"text", text}};
    return mail;
  };
  auto texts = [](const std::vector<Mail>& mails) {
    std::vector<std::string> out;
    out.reserve(mails.size());
    for (const Mail& mail : mails) {
      out.push_back(JsonValue(mail.body, "text", ""));
    }
    return out;
  };
  auto all = [](const Mail&) { return true; };

  MailboxWatch watch("recipient");
  CHECK(watch.Get() >= 0);
  CHECK(SendMail(note("a", "first")).empty());
  pollfd ready{watch.Get(), POLLIN, 0};
  CHECK(poll(&ready, 1, 1000) == 1);
  watch.Drain();
  CHECK(SendMail(note("a", "second")).empty());
  CHECK(PendingMail("recipient").size() == 2);
  std::vector<Mail> taken = TakeMail("recipient", all);
  CHECK(texts(taken) == std::vector<std::string>({"first", "second"}));
  CHECK(TakeMail("recipient", all).empty());

  // Taken but never acknowledged: a restarted runtime receives it again.
  RecoverMail("recipient");
  CHECK(texts(TakeMail("recipient", all)).size() == 2);
  AckMail("recipient", {taken[0].id, taken[1].id});
  RecoverMail("recipient");
  CHECK(PendingMail("recipient").empty());

  CHECK(SendMail(note("b", "later")).empty());
  CHECK(TakeMail("recipient", [](const Mail&) { return false; }).empty());
  CHECK(PendingMail("recipient").size() == 1);
  TakeMail("recipient", all);

  CHECK(SendMail(note("c", "same")).empty());
  CHECK(SendMail(note("c", "same")).empty());
  CHECK(texts(TakeMail("recipient", all)) ==
        std::vector<std::string>({"same"}));
  // A named mail sent again is dropped. Another mail that happens to say the
  // same is a message of its own: a thread that reports twice is heard twice.
  Mail named = note("c", "done");
  named.id = "first-report";
  CHECK(SendMail(named).empty());
  CHECK(SendMail(named).empty());
  CHECK(PendingMail("recipient").size() == 1);
  named.id = "second-report";
  CHECK(SendMail(named).empty());
  CHECK(texts(TakeMail("recipient", all)) ==
        std::vector<std::string>({"done", "done"}));

  Mail looping = note("d", "again");
  looping.hops = kMailMaxHops + 1;
  CHECK(!SendMail(looping).empty());
  for (size_t i = 0; i < kMailSenderPerMinute; ++i) {
    CHECK(SendMail(note("e", "burst " + std::to_string(i))).empty());
  }
  CHECK(!SendMail(note("e", "one too many")).empty());
  // A thread's finished turn is heard however much it has said.
  Mail report = note("e", "finished");
  CHECK(SendMail(report, /*rate_limited=*/false).empty());
  CHECK(!SendMail(note("f", std::string(kMailBytes, 'x'))).empty());
  TakeMail("recipient", all);

  Mail stale = note("g", "stale");
  stale.expires_ms = 1;
  CHECK(SendMail(stale).empty());
  const fs::path corrupt =
      fs::path(MailboxDir("recipient")) / "new" / "0000000000001-bad.json";
  std::ofstream(corrupt) << "{not json";
  CHECK(TakeMail("recipient", all).empty());
  CHECK(!fs::exists(corrupt));
  CHECK(PendingMail("recipient").empty());

  CHECK(!SendMail([&] {
           Mail escape = note("h", "x");
           escape.to = "../escape";
           return escape;
         }())
             .empty());
  CHECK(TakeMail("../escape", all).empty());
}

TEST_CASE(TestSessionMail) {
  namespace fs = std::filesystem;
  TestWorkspace workspace("session-mail");
  const fs::path dir = workspace.workspace;
  auto save = [&](const fs::path& file, const std::string& parent = "") {
    json fields = {{"cwd", CanonicalCwd()}, {"title", "T"}};
    if (!parent.empty()) {
      fields[kSessionHeaderAgent] = {{"parent", SessionIdFor(parent)}};
    }
    return WriteSessionFile(file, fields);
  };
  const std::string parent = save(dir / "parent.json");
  const std::string child = save(dir / "child.json", parent);
  const std::string sibling = save(dir / "sibling.json", parent);
  const std::string grandchild = save(dir / "grandchild.json", child);
  const std::string stranger = save(dir / "stranger.json");

  // Parent, child and sibling, and nobody else: not a grandparent, nor
  // another session of the folder, whatever the approval mode.
  const ApprovalMode before = CurrentApprovalMode();
  SetApprovalMode(ApprovalMode::kYolo);
  const struct {
    std::string from, to;
    bool may;
  } rules[] = {
      {parent, child, true},       {child, parent, true},
      {child, sibling, true},      {grandchild, child, true},
      {parent, grandchild, false}, {grandchild, sibling, false},
      {parent, stranger, false},   {stranger, child, false},
  };
  for (const auto& rule : rules) {
    CHECK(MayMail(SessionParty(rule.from), SessionParty(rule.to)) == rule.may);
  }
  // A fork reports to the conversation it branched from, and writes it
  // nothing else; nobody else's report goes there.
  auto named = [&](const char* file, const char* id, const char* source) {
    return WriteSessionFile(dir / file, {{"cwd", CanonicalCwd()},
                                         {"session_id", id},
                                         {kSessionHeaderParent, source}});
  };
  const std::string origin = named("origin.json", "origin-id", "");
  const std::string fork = named("fork.json", "fork-id", "origin-id");
  CHECK(ForkSourcePath(fork) == origin);
  CHECK(ForkSourcePath(origin).empty());
  CHECK(MayMail(SessionParty(fork), SessionParty(origin), true));
  CHECK(!MayMail(SessionParty(fork), SessionParty(origin)));
  CHECK(!MayMail(SessionParty(origin), SessionParty(fork), true));
  CHECK(!MayMail(SessionParty(stranger), SessionParty(origin), true));
  SetApprovalMode(before);

  // The label says who wrote, from how the sender stands to the recipient;
  // the body says how long it is and who sent it, as data.
  auto received = [](const SessionMail& mail) {
    CHECK(SendSessionMail(mail).empty());
    const std::vector<Mail> taken =
        TakeMail(SessionIdFor(mail.to_path), [](const Mail&) { return true; });
    return taken.size() == 1 && taken[0].sender_path == mail.from_path
               ? taken[0].body
               : json();
  };
  json guidance =
      received({.from_path = parent, .to_path = child, .text = "go on"});
  CHECK(guidance["text"] == "[parent guidance]\ngo on");
  CHECK(guidance["envelope"] == std::string("[parent guidance]\n").size());
  CHECK(guidance["agent"] == json({{"session", SessionIdFor(parent)},
                                   {"title", "T"},
                                   {"outcome", "note"}}));
  const std::string label = "[session T (" + SessionIdFor(sibling) + ")]\n";
  json note =
      received({.from_path = sibling, .to_path = child, .text = "hello"});
  CHECK(note["text"] == label + "hello");
  CHECK(note["envelope"] == label.size());
  CHECK(!note.contains("state"));
  json report = received({.from_path = child,
                          .to_path = parent,
                          .text = "done",
                          .envelope = "[event]\n",
                          .report = true});
  CHECK(report["text"] == "[event]\ndone");
  CHECK(!report.contains("agent"));
  CHECK(!SendSessionMail({.from_path = stranger, .to_path = child}).empty());
  // Hops come from the mail that started the turn: sessions answering each
  // other stop at kMailMaxHops.
  CHECK(!SendSessionMail({.from_path = parent,
                          .to_path = child,
                          .text = "loop",
                          .hops = kMailMaxHops})
             .empty());
}

// What this process may use: known on Linux, from its cgroup or the
// machine; unknown elsewhere.
TEST_CASE(TestMemoryLimit) {
#ifdef __linux__
  CHECK(MemoryLimitBytes() > MiB(16));
#else
  CHECK(MemoryLimitBytes() == 0);
#endif
}

}  // namespace uagent
