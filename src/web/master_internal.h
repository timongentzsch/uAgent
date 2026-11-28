// Copyright 2026 Timon Gentzsch

#ifndef UAGENT_SRC_WEB_MASTER_INTERNAL_H_
#define UAGENT_SRC_WEB_MASTER_INTERNAL_H_
// The web host's Master class, defined across the master*.cc files.

#define CPPHTTPLIB_NO_EXCEPTIONS
#define CPPHTTPLIB_NO_DEFAULT_USER_AGENT

#include <httplib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "include/app/session_host.h"
#include "include/app/terminal.h"
#include "include/browser/browser.h"
#include "include/core/file_watch.h"
#include "include/core/settings_store.h"
#include "include/core/thread_annotations.h"
#include "include/core/time.h"
#include "include/web/protocol.h"
#include "include/web/push.h"
#include "include/web/remote_hosts.h"

// The web host's private names live in uagent::web::master, so the helpers
// below (Reply, Error, ...) cannot clash with any other symbol in the binary.
namespace uagent::web::master {

using Clock = std::chrono::steady_clock;
using Request = httplib::Request;
using Response = httplib::Response;

// Read by the signal handler and the delayed restart thread, written by
// Run(): a lock-free atomic is safe in both, sig_atomic_t not across threads.
extern std::atomic<int> shutdown_fd;

void Reply(Response& response, const json& value, int status = 200);
void Error(Response& response, const std::string& error, int status = 400);
bool EqualSecret(std::string_view a, std::string_view b);
// Whether an Accept-Encoding header takes gzip.
bool AcceptsGzip(const std::string& header);
inline constexpr char kHostDisconnected[] =
    "Host is disconnected. Choose Connect or Reconnect.";
// `request` answered by the remote execution context `target` names, or the
// error of a disconnected host, which has none.
json RemoteCall(const json& target, json request);
// A file's bytes under a policy that lets none of it act on this origin:
// shown in the browser when `inline_view`, else saved as `name`.
void ServeFile(Response& response, std::string bytes, const std::string& mime,
               const std::string& name, bool inline_view);

// Serves one viewer of a shell over its socket until either side ends; the
// output that ended it says whether the shell did.
TerminalOutput RelayTerminal(
    httplib::ws::WebSocket& socket,
    const std::function<std::optional<TerminalOutput>()>& read,
    const std::function<bool(const std::string&)>& write,
    const std::function<bool(uint16_t, uint16_t)>& resize,
    const std::function<void()>& wake);

// Browser instances "0" to "4", each watched by at most one viewer.
inline constexpr size_t kViewerInstances = 5;

struct Device {
  std::string id, token, name;
  int64_t expires = 0;
  bool Active() const { return expires > NowMillis(); }
};
class Master {
 public:
  Master(WebOptions options, std::string executable, std::string directory);

  bool Initialize(std::string& error);
  int Run();
  bool Reexec() const { return reexec_; }

 private:
  void RegisterApiRoutes();
  void RegisterRemoteRoutes();
  void RegisterBrowserRoutes();
  void RegisterTerminalRoutes();
  // The folders' shells, as every device lists them; null with the terminal
  // turned off.
  json TerminalList() const;
  void TerminalSocket(const Request& request, httplib::ws::WebSocket& socket);
  bool RegisterAssetRoutes(std::string& error);
  const std::string* ExpectedOrigin(const Request& request) const;
  static std::string ConfiguredDetail();
  static bool ConfiguredThinking();
  void PublishSettings();
  std::string Pair() UAGENT_REQUIRES(mutex_);
  json PublicDevices() const UAGENT_REQUIRES(mutex_);
  void LoadDevices();
  bool SaveDevices() const UAGENT_REQUIRES(mutex_);
  std::string WebSocketDevice(const Request& request);
  std::string DeviceId(const Request& request) const UAGENT_REQUIRES(mutex_);
  void Authenticate(const Request& request, Response& response);
  void Snapshot(const Request&, Response&);
  void Search(const Request&, Response&);
  void Command(const Request&, Response&);
  void Events(const Request&, Response&);
  void Upload(const Request&, Response&, const httplib::ContentReader&);
  void AssetRead(const Request&, Response&);
  // An upload, or a stored one read back, is the largest body; every other
  // request stays within a transfer.
  size_t LargestBody() const {
    return std::max(kTransferBytes,
                    MiB(static_cast<size_t>(options_.upload_mb)));
  }
  // A files operation on a conversation's folder, on the host it is on.
  json WorkspaceFiles(const WorkspaceIdentity& workspace,
                      const std::string& session, json operation);
  void FileOrigin(const Request&, Response&);
  void Files(const Request&, Response&);
  void FileWrite(const Request&, Response&);
  // A conversation's folder, read only, for sandboxed pages that carry no
  // cookie: the token in the path is the grant.
  void PreviewGrant(const Request&, Response&);
  // A device receives the URL path, a worker receives its private grant file.
  std::string PreviewAddress(const std::string& id, bool worker = false);
  struct PreviewToken {
    std::string token, workspace_key;
    // A running worker reads its current grant here for each file it opens.
    std::string file;
  };
  void PublishWorkerPreview(PreviewToken& grant);
  void RevokePreviews();
  void ClearWorkerPreviews() const;
  void Picture(const Request&, Response&, const WorkspaceIdentity& workspace);
  void Preview(const Request&, Response&);
  void Library(const Request&, Response&);
  void LibraryDelete(const Request&, Response&);

  WebOptions options_;
  std::string executable_, directory_, local_, local_authority_, origin_,
      authority_, epoch_, secret_;
  std::string pair_ UAGENT_GUARDED_BY(mutex_);
  session::SessionHost host_;
  Clock::time_point pair_deadline_ UAGENT_GUARDED_BY(mutex_){};
  Clock::time_point auth_window_ UAGENT_GUARDED_BY(mutex_){};
  int auth_attempts_ UAGENT_GUARDED_BY(mutex_) = 0;
  httplib::Server server_;
  std::mutex mutex_;
  std::mutex settings_mutex_;
  FileStamp settings_ UAGENT_GUARDED_BY(settings_mutex_) =
      SnapshotFile(SettingsPath());
  Pipe host_wake_;
  std::vector<Device> devices_ UAGENT_GUARDED_BY(mutex_);
  // Preview tokens by session id, lasting until the host stops or a device
  // is revoked. Their own lock: the host asks for one while starting a runtime.
  std::mutex previews_mutex_;
  std::map<std::string, PreviewToken> previews_
      UAGENT_GUARDED_BY(previews_mutex_);
  // The script every previewed page runs first (web/public/design-helper.js).
  std::string design_helper_;
  // The open event streams, oldest first. Each holds a flag that ends it at
  // its next step.
  std::list<std::shared_ptr<std::atomic<bool>>> streams_
      UAGENT_GUARDED_BY(mutex_);
  struct Receipt {
    std::string fingerprint;
    json outcome;
    bool handling = true;
    std::string worker_request;
  };
  // A receipt still pending asks the host whether its worker has answered.
  void RefreshReceipt(Receipt& receipt, const std::string& request_id)
      UAGENT_REQUIRES(mutex_);
  // One command as its handler sees it, and what the handler answers.
  struct CommandCall {
    json command;
    const std::string& device;
    const std::string& request_id;
    Response& response;
    json outcome;
    std::string error{};
    // The runtime request that will settle a receipt left pending.
    std::string worker_request{};
    // What to answer instead when the device no longer authenticates
    // after a handler that ran without mutex_.
    const char* revoked = nullptr;
  };
  // Handlers of Command's table. Only those that change the devices run
  // under mutex_; the rest run without it, and Command takes it back.
  void RevokeDevice(CommandCall& call) UAGENT_REQUIRES(mutex_);
  void TestNotification(CommandCall& call);
  void BrowserCommand(CommandCall& call);
  void ManagementCommand(CommandCall& call);
  void SpaceCommand(CommandCall& call);
  void PinsCommand(CommandCall& call);
  void RestartConversations(CommandCall& call);
  void RestartHost(CommandCall& call);
  void UpdateCommand(CommandCall& call);
  void ConfigCommand(CommandCall& call);
  void TerminalCommand(CommandCall& call);
  // A remote host's shells; false when the command or socket names none, so
  // it is a local one.
  bool RemoteTerminalCommand(CommandCall& call);
  bool RemoteTerminalSocket(const std::string& id,
                            httplib::ws::WebSocket& socket);
  // The folder shells saved before a restart.
  void LoadRemoteTerminals();
  // Ends a remote shell and drops its record, even with its host out of
  // reach; with `unviewed`, only a page's shell no socket ever showed.
  void ForgetRemoteTerminal(const std::string& id, bool unviewed = false);
  void SessionCommand(CommandCall& call);
  json BrowserControl(const json& command, const std::string& device,
                      const std::string& request_id, std::string& error);
  std::map<std::string, Receipt> requests_ UAGENT_GUARDED_BY(mutex_);
  std::deque<std::string> request_order_ UAGENT_GUARDED_BY(mutex_);
  std::atomic<bool> stopping_{false};
  // Set by a restart from the settings: MasterMain re-execs after shutdown.
  std::atomic<bool> reexec_{false};
  std::unique_ptr<PushSender> push_;
  std::unique_ptr<RemoteHosts> remotes_;
  browser::ServiceProcess browser_process_;
  std::array<std::atomic<bool>, kViewerInstances> viewer_active_{};
  // Null while web.terminal is off.
  std::unique_ptr<Terminals> terminals_;
  // The update a person started: whether its installer still runs, and what
  // the last one printed and why it failed.
  std::mutex update_mutex_;
  json update_ UAGENT_GUARDED_BY(update_mutex_) = json::object();
  std::jthread updater_;
  std::atomic<bool> chrome_checking_{false};
  std::jthread chrome_updater_;
  std::jthread update_checker_;
  std::atomic<size_t> terminal_sockets_{0};
  mutable std::mutex remote_terminals_mutex_;
  json remote_terminals_ UAGENT_GUARDED_BY(remote_terminals_mutex_) =
      json::array();
};

}  // namespace uagent::web::master

#endif  // UAGENT_SRC_WEB_MASTER_INTERNAL_H_
