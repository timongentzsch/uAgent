// Copyright 2026 Timon Gentzsch

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "include/agent/transcript.h"
#include "include/app/library.h"
#include "include/app/schedule.h"
#include "include/app/session.h"
#include "include/app/session_host.h"
#include "include/core/capture.h"
#include "include/core/config_registry.h"
#include "include/core/events.h"
#include "include/core/fs.h"
#include "include/core/signals.h"
#include "include/core/strings.h"
#include "include/core/time.h"
#include "include/core/turn_status.h"
#include "include/core/usage.h"
#include "include/media/attachments.h"

namespace uagent::session {
namespace {
SessionStatus LiveStatus(const HostSession& session) {
  return session.closing                    ? SessionStatus::kClosing
         : !session.pending.is_null()       ? SessionStatus::kWaiting
         : !session.state.contains("route") ? SessionStatus::kStarting
         : session.turn_active              ? SessionStatus::kRunning
         : session.command_busy             ? SessionStatus::kProcessing
                                            : SessionStatus::kIdle;
}

// Sets next["view"]: the held view merged with what the worker sent. Returns
// the changed nodes' patches, or null when a browser must take the whole view.
json MergeView(HostSession& session, json& next) {
  json view = json::object();
  auto held = session.state.find("view");
  const bool same = held != session.state.end();
  if (same) view = std::move(*held);
  json fields = json::object();
  for (auto it = view.begin(); it != view.end(); ++it) {
    if (it.key() != "nodes") fields[it.key()] = it.value();
  }
  json patches = json::array();
  size_t dropped = 0;
  if (const json* checkpoint_view = JsonObject(next, "view")) {
    for (auto it = checkpoint_view->begin(); it != checkpoint_view->end();
         ++it) {
      if (it.key() != "nodes") view[it.key()] = it.value();
    }
    if (const json* nodes = JsonArray(*checkpoint_view, "nodes")) {
      dropped = MergeNodes(view, *nodes, &patches);
    }
  }
  if (!view.contains("nodes")) view["nodes"] = json::array();
  bool whole = !same;
  for (auto it = view.begin(); it != view.end() && !whole; ++it) {
    // Rows bounded out move `before` and `more`; a browser keeps its own.
    const bool bounded =
        dropped && (it.key() == "before" || it.key() == "more");
    whole = it.key() != "nodes" && !bounded &&
            JsonValue(fields, it.key().c_str(), json()) != it.value();
  }
  next["view"] = std::move(view);
  return whole ? json(nullptr) : patches;
}

// The tool result a browser may ask to see in full, kept while it is recent.
void RetainExchange(HostSession& session, const json& data) {
  const std::string detail = JsonValue(data, "detail_id", "");
  if (detail.empty()) return;
  if (session.active_exchanges.size() >= kMaxActiveExchanges) {
    session.active_exchanges.erase(session.active_exchanges.begin());
  }
  session.active_exchanges[detail] = {
      {"request",
       {{"name", JsonValue(data, "name", "")},
        {"arguments", "retained with tool call"}}},
      {"response", JsonValue(data, "result", "")},
      {"complete", true}};
}
}  // namespace

std::string SessionHost::RunResultFor(const std::string& outcome) {
  return outcome == "complete"      ? "completed"
         : outcome == "interrupted" ? "interrupted"
                                    : "failed";
}

std::shared_ptr<HostSession> SessionHost::CreateSession(
    const std::string& cwd, const std::string& path, const std::string& title,
    std::string& error, const std::string& host) {
  if (sessions_.size() >= kMaxSessions) {
    error = "session catalogue limit reached";
    return {};
  }
  if (!EnsurePrivateDirectory(
          std::filesystem::path(path).parent_path().string()) ||
      !EnsurePrivateDirectory(directory_ + "/" + kDraftsDir)) {
    error = "cannot create private session directory";
    return {};
  }
  auto session = std::make_shared<HostSession>();
  session->cwd = cwd;
  session->host = host;
  session->path = path;
  session->id = SessionIdFor(path);
  session->title = title.empty() ? "New conversation" : title;
  session->draft_title = title;
  session->status = SessionStatus::kDraft;
  session->updated = NowMillis();
  if (!WriteDraft(*session, title, session->updated)) {
    error = "cannot persist draft identity";
    return {};
  }
  sessions_[session->id] = session;
  return session;
}

bool SessionHost::WriteDraft(const HostSession& session,
                             const std::string& title, int64_t updated) const {
  std::string error;
  return WritePrivateFile(
      directory_ + "/" + kDraftsDir + "/" + session.id + ".json",
      JsonDump({{"cwd", session.cwd},
                {"host", session.host},
                {"path", session.path},
                {"id", session.id},
                {"title", title},
                {"updated", updated}}),
      error);
}

bool SessionHost::IsCurrentLocked(const HostSession* session) const {
  auto owner = sessions_.find(session->id);
  return owner != sessions_.end() && owner->second.get() == session;
}

void SessionHost::PublishLifecycle(const HostSession& session, json frame) {
  frame["metadata"] = Metadata(session);
  Record(session.id, session.generation, std::move(frame),
         !session.run_id.empty());
}

Connection SessionHost::OpenRuntime(const HostSession& session, bool create,
                                    std::string& error) const {
  Options options;
  if (!session.launch.empty()) {
    const std::string model = JsonValue(session.launch, "model", "");
    if (!model.empty()) {
      options.overrides[Cfg("UAGENT_MODEL").EnvName()] = model;
    }
    options.overrides[Cfg("UAGENT_APPROVAL").EnvName()] =
        JsonValue(session.launch, "permissions", "ask");
  }
  options.host = session.host;
  if (!session.host.empty()) {
    options.execution =
        remote_target_ ? remote_target_(session.host, session.cwd, session.id)
                       : json();
    if (options.execution.is_null()) {
      error = "Remote host is disconnected. Choose Connect or Reconnect.";
      return {};
    }
  }
  if (preview_) options.preview = preview_(session.id);
  Connection connection = create ? Open(executable_, session.cwd, session.path,
                                        session.draft_title, options, error)
                                 : Connect(session.path);
  return connection;
}

void SessionHost::DeactivateLocked(HostSession& session) {
  session.closing = false;
  session.pid = -1;
  {
    std::lock_guard send_lock(session.send_mutex);
    session.generation.clear();
    session.socket.Reset();
  }
  session.status = SessionStatus::kSaved;
  session.error.clear();
  // A saved conversation is read from disk.
  session.state = {{"turn_status", kIdleStatus}};
  PublishLifecycle(session, {{"kind", "deactivated"}});
}

void SessionHost::Received(HostSession* session, json frame) {
  UniqueLock lock(mutex_);
  if (!IsCurrentLocked(session) ||
      JsonValue(frame, "session_id", "") != session->id ||
      JsonValue(frame, "generation", "") != session->generation) {
    return;
  }
  const uint64_t sequence = JsonValue(frame, "sequence", uint64_t{0});
  if (sequence) {
    if (sequence <= session->runtime_sequence) {
      return;
    }
    session->runtime_sequence = sequence;
  }
  const std::string kind = JsonValue(frame, "kind", "");
  if (kind == "retiring") {
    // The runtime has nothing to do and stops once nobody holds it: let go.
    session->closing = true;
    session->stop.Wake();
    return;
  }
  if (kind == "outcome") {
    // A fork receipt must not become visible until its new conversation is
    // in the catalogue, nor a detach's before the list has it; clients can
    // inspect it immediately after the receipt.
    if (const json result = JsonValue(frame, "result", json::object());
        JsonValue(result, "forked", false) ||
        JsonValue(result, "detached", false)) {
      lock.unlock();
      RefreshCatalogue(true);
      lock.lock();
    }
    if (!outcomes_.ResolveOutcome(*session, frame)) {
      if (!session->run_id.empty() && !JsonValue(frame, "accepted", false)) {
        session->error =
            JsonValue(frame, "error", "scheduled submission failed");
        session->run_result = "failed";
      }
      return;
    }
  } else {
    if (!ApplyRuntimeFrame(*session, frame)) return;
    // Clients adopt the host's lifecycle status rather than re-deriving it.
    if (kind == "state" || kind == "turn_status") {
      frame["metadata"] = Metadata(*session);
    }
  }
  // A scheduled run or a pending restart wakes the scheduler, which acts
  // once the turn has ended.
  Record(session->id, session->generation, std::move(frame),
         !session->run_id.empty() || session->restart);
  if (kind == "gap") {
    lock.unlock();
    session->Send(ControlFrame("refresh"));
  }
}

bool SessionHost::RecycleStaleWorkerLocked(
    const std::shared_ptr<HostSession>& session, UniqueLock& lock) {
  // A worker from another build of the executable is recycled, and so is one
  // asked to restart; one whose executable cannot be stated is left alone.
  const std::string current = FileIdentity(executable_);
  if ((current.empty() || current == session->binary) && !session->restart) {
    return false;
  }
  // An upgrade is not a request to cancel work. The scheduler revisits a
  // pending restart after the worker reports that it has become idle.
  if (session->RestartBusy()) {
    session->restart = true;
    return false;
  }
  DebugLog("worker_binary_recycle", {{"session", session->id}});
  // Claimed now, so no other pass starts a second recycle while this one
  // waits; restored if the worker keeps running.
  const bool restart = std::exchange(session->restart, false);
  session->Send(ControlFrame("close"));
  changed_.wait_for(lock, kWorkerShutdownTimeout,
                    [&] { return session->exited.load(); });
  if (!session->exited) {
    session->restart = restart;
    return false;
  }
  session->pid = -1;
  if (session->reader.joinable()) {
    mutex_.unlock();
    session->reader.join();
    mutex_.lock();
  }
  return true;
}

bool SessionHost::ActivateLocked(const std::shared_ptr<HostSession>& session,
                                 std::string& error, UniqueLock& lock,
                                 bool create) {
  if (session->closing) {
    error = "session is closing";
    return false;
  }
  bool create_now = create;
  for (int attempt = 0;; ++attempt) {
    // A command that arrives while another starts the runtime waits for that
    // start: it then finds the runtime, or starts it itself.
    if (session->connecting) {
      changed_.wait(lock, [&] { return !session->connecting || stopping_; });
      if (stopping_ || !IsCurrentLocked(session.get())) {
        error = "session was closed while starting";
        return false;
      }
    }
    if (session->pid > 0 && !session->exited) {
      if (!RecycleStaleWorkerLocked(session, lock)) return true;
      create_now = true;  // recycled: fall through to a fresh spawn
    }
    session->connecting = true;
    if (session->reader.joinable()) {
      mutex_.unlock();
      session->reader.join();
      mutex_.lock();
      if (stopping_ || !IsCurrentLocked(session.get())) {
        session->connecting = false;
        changed_.notify_all();
        error = "session was closed while joining its prior runtime";
        return false;
      }
    }
    mutex_.unlock();
    auto connected = OpenRuntime(*session, create_now, error);
    mutex_.lock();
    session->connecting = false;
    changed_.notify_all();
    if (stopping_ || !IsCurrentLocked(session.get())) {
      error = "session was closed while connecting";
      return false;
    }
    if (!connected.socket || !session->stop.Open()) return false;
    if (session->generation != connected.generation) {
      session->runtime_sequence = 0;
    }
    {
      std::lock_guard send_lock(session->send_mutex);
      session->socket = std::move(connected.socket);
      session->generation = connected.generation;
    }
    session->pid = connected.pid;
    session->binary = std::move(connected.binary);
    session->exited = false;
    session->status = SessionStatus::kStarting;
    session->error.clear();
    session->reader = std::thread([this, session = session.get()] {
      ReadFrames(session->socket.Get(), session->stop.read.Get(), kFrameBytes,
                 [&](json frame) {
                   Received(session, std::move(frame));
                   return !stopping_;
                 });
      std::lock_guard state_lock(mutex_);
      if (IsCurrentLocked(session)) {
        outcomes_.FailPending(*session);
        // Only a runtime that ends in the middle of work was interrupted;
        // one that ends with nothing under way is simply saved.
        const bool working = session->turn_active || session->command_busy;
        session->turn_active = false;
        session->pending = nullptr;
        if (session->closing || !working) {
          DeactivateLocked(*session);
        } else {
          session->status = SessionStatus::kInterrupted;
          session->state["turn_status"] = "Interrupted";
          // Shown as a turn the person stopped is: its runtime is gone.
          session->state["stop"] = {{"reason", "cancelled"}};
          PublishLifecycle(*session,
                           {{"kind", "state"},
                            {"state", session::LightState(session->state)}});
        }
      }
      session->exited = true;
      changed_.notify_all();
    });
    // A worker adopted through Connect may predate the executable: it is
    // recycled through the same gate, then spawned.
    if (RecycleStaleWorkerLocked(session, lock)) {
      if (attempt > 0) {
        error = "worker binary changed during activation";
        return false;
      }
      create_now = true;
      continue;
    }
    PublishLifecycle(*session, {{"kind", "activated"}});
    return true;
  }  // for (attempt): single pass unless a stale worker recycled above
}

void SessionHost::ApplyStateFrame(HostSession& session, json& frame) {
  auto sent = frame.find("state");
  json next = sent != frame.end() ? std::move(*sent) : json::object();
  json rows = MergeView(session, next);
  // Between checkpoints the worker sends only light state: keep the rest.
  std::vector<const char*> resent;
  for (const char* field : session::kCheckpointFields) {
    if (!next.contains(field)) {
      if (session.state.contains(field)) {
        next[field] = std::move(session.state[field]);
      }
    } else if (const auto held = session.state.find(field);
               std::string_view(field) != "view" &&
               (held == session.state.end() ? !next[field].is_null()
                                            : *held != next[field])) {
      resent.push_back(field);
    }
  }
  session.state = std::move(next);
  // Browsers hold the host's view and apply node patches to it. A checkpoint
  // goes as changed rows plus light state; the whole view only when they
  // could not follow it row by row.
  const bool checkpoint = JsonValue(frame, "checkpoint", false);
  const bool whole = checkpoint && rows.is_null();
  frame["state"] = whole ? session.state : session::LightState(session.state);
  if (checkpoint && !whole) {
    for (const char* field : resent) {
      frame["state"][field] = session.state[field];
    }
    for (json& patch : rows) {
      Record(session.id, session.generation, std::move(patch),
             !session.run_id.empty() || session.restart);
    }
  }
  if (session.state.contains("suggestion")) {
    session.suggestion = session.state["suggestion"];
  }
  session.pending = JsonValue(frame, "pending", json(nullptr));
  session.turn_active = JsonValue(frame, "busy", false);
  session.command_busy = JsonValue(frame, "command_busy", false);
  session.guidance = JsonValue(frame, "guidance", uint64_t{0});
  session.status = LiveStatus(session);
  if (checkpoint) {
    if (!session.run_id.empty() && !session.turn_active) {
      if (const auto* nodes = JsonArray(session.state["view"], "nodes")) {
        for (auto it = nodes->rbegin(); it != nodes->rend(); ++it) {
          if (JsonValue(*it, "kind", "") != "footer") continue;
          session.run_result =
              RunResultFor(JsonValue((*it)["summary"], "outcome", "error"));
          break;
        }
      }
    }
    if (!session.run_result.empty()) session.run_checkpoint = true;
    session.live_truncated = false;
    session.active_exchanges.clear();
    session.change_paths.clear();
    session.updated = NowMillis();
    const std::string title = JsonValue(session.state, "title", "");
    if (!title.empty()) session.title = title;
  }
  frame["updated"] = session.updated;
}

void SessionHost::RecordRunEvent(HostSession& session, const std::string& type,
                                 json& frame) {
  if (!session.run_id.empty()) {
    if (type == AppType(EventId::kTurnCompleted)) {
      const std::string outcome = JsonValue(frame["data"], "outcome", "error");
      session.run_result = RunResultFor(outcome);
      if (session.run_result == "failed") {
        session.error = "Turn ended: " + outcome;
      }
    } else if (type == AppType(EventId::kTurnStopped)) {
      session.run_result = "interrupted";
    } else if (type == AppType(EventId::kError)) {
      session.error = JsonValue(frame["data"], "error", "scheduled run failed");
    }
  }
}

bool SessionHost::ApplyRuntimeFrame(HostSession& session, json& frame) {
  const std::string kind = JsonValue(frame, "kind", "");
  if (kind == "state") {
    ApplyStateFrame(session, frame);
    return true;
  }
  if (kind == "turn_status") {
    session.state["turn_status"] = JsonValue(frame, "turn_status", kIdleStatus);
    session.state["phase"] = JsonValue(frame, "phase", "working");
    session.state["turn_tool_calls"] =
        JsonValue(frame, "turn_tool_calls", int64_t{0});
    session.turn_active = JsonValue(frame, "busy", false);
    session.status = LiveStatus(session);
    return true;
  }
  if (kind == "gap") {
    session.live_truncated = true;
    return true;
  }
  if (kind == "error") {
    session.error = JsonValue(frame, "error", "worker failed");
    session.status = SessionStatus::kFailed;
    return true;
  }
  if (kind != "event") return true;
  const std::string type = JsonValue(frame, "type", "");
  RecordRunEvent(session, type, frame);
  json patches = json::array();
  ApplySessionEvent(session.state, type, frame["data"], &patches);
  if (type == AppType(EventId::kToolResult)) {
    RetainExchange(session, frame["data"]);
  }
  if (type == AppType(EventId::kMessageChanged)) {
    session.incoming =
        std::max(session.incoming,
                 JsonValue(frame["data"]["node"], "incoming", uint64_t{0}));
  }
  // A call's result and its saved node both name a whole diff's path; the
  // first to arrive lets the host serve it.
  if (const std::string path = JsonValue(frame["data"], "change_path", "");
      !path.empty()) {
    const json& data = frame["data"];
    session.change_paths[data.contains("node")
                             ? JsonValue(data["node"], "id", "")
                             : JsonValue(data, "detail_id", "")] = path;
  }
  // Browsers receive what changed in the host's view instead of the events
  // that changed it, so they apply rows and never re-derive them.
  if (type == AppType(EventId::kResponseStarted) ||
      type == AppType(EventId::kAnswerDelta) ||
      type == AppType(EventId::kReasoningDelta) ||
      type == AppType(EventId::kResponseFinished) ||
      type == AppType(EventId::kToolCall) ||
      type == AppType(EventId::kToolResult) ||
      type == AppType(EventId::kMessageChanged)) {
    if (patches.empty()) return false;
    // One event can change several nodes: all but the last go out here,
    // the last in the event's place.
    const json time = frame["time"];
    for (json& patch : patches) patch["time"] = time;
    for (size_t index = 0; index + 1 < patches.size(); ++index) {
      Record(session.id, session.generation, std::move(patches[index]),
             !session.run_id.empty() || session.restart);
    }
    frame = std::move(patches.back());
  }
  return true;
}

}  // namespace uagent::session
