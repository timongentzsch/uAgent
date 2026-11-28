// Copyright 2026 Timon Gentzsch
#ifndef UAGENT_INCLUDE_BROWSER_BROWSER_H_
#define UAGENT_INCLUDE_BROWSER_BROWSER_H_
// Shared definitions of the browser service: its data directory, sockets,
// timeouts and the call clients make to it.

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "include/core/fd.h"
#include "include/core/json.h"

namespace uagent::browser {

// The agent's own browser, "0", and the research browsers beside it.
inline constexpr int kBrowserInstances = 5;
// The index an instance id names, -1 for none.
inline int InstanceIndex(std::string_view id) {
  return id.size() == 1 && id[0] >= '0' && id[0] < '0' + kBrowserInstances
             ? id[0] - '0'
             : -1;
}
// Profile flushes get a bounded grace period before a child is killed.
inline constexpr int kChildShutdownGraceMs = 5000;
// Tabs the agent is shown; more than these it cannot tell apart anyway.
inline constexpr size_t kListedTabs = 16;
// Chrome and Xvnc may each consume their grace; allow another for cleanup.
inline constexpr int kServiceShutdownGraceMs = 3 * kChildShutdownGraceMs;

// How long a caller waits on the service: a probe answers at once or not at
// all, an action may drive the page.
inline constexpr int kRequestDefaultMs = 15000;
inline constexpr int kProbeMs = 1000;
inline constexpr int kActionMs = 30000;
// One read or write on the remote-framebuffer socket, and on Chrome's pipe.
inline constexpr int kRfbIoMs = 2000;
inline constexpr int kCdpIoMs = 10000;
// A new service answers its first ping, and Xvnc binds its socket, within.
inline constexpr int kServiceStartMs = 2000;
inline constexpr int kPingMs = 100;
inline constexpr int kRfbSocketWaitMs = 3000;
// A cold start reads all of Chrome from disk before it answers; it may take
// what an action's caller can spare after the service and Xvnc started.
inline constexpr int kChromeStartMs =
    kActionMs - kServiceStartMs - kRfbSocketWaitMs;
// The display Chrome runs on.
inline constexpr int kScreenWidth = 1280;
inline constexpr int kScreenHeight = 800;
// How much of a page's text one read carries; the page script cuts there.
inline constexpr int kPageTextChars = 12000;

// One private directory for the browser profiles; empty disables the browser.
std::string DataDirectory();
// For the web host, from its config; all else reads UAGENT_BROWSER_DATA.
void SetDataDirectory(std::string path);
std::string SocketPath();
std::string RfbPath(const std::string& instance = "0");
// scheme://host[:port] of an HTTP(S) address, normalized; empty for any other.
std::string Origin(const std::string& url);
bool EnsureDataDirectory(const std::string& path);

struct ServiceProcess {
  ~ServiceProcess();
  pid_t pid = -1;
  Fd owner;
};

// Starts the service only; Chrome and Xvnc wait for the first browser action.
bool StartService(const std::string& executable, ServiceProcess& process,
                  std::string& error);
int ServiceMain(int owner_fd);

// One bounded request/reply per connection; no caller-selected CDP method.
// What Request answers when the service took longer than the caller waits.
inline constexpr char kServiceTimedOut[] =
    "browser service timed out or disconnected";
json Request(const json& command, int timeout_ms = kRequestDefaultMs);

}  // namespace uagent::browser

#endif  // UAGENT_INCLUDE_BROWSER_BROWSER_H_
