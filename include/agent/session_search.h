// Copyright 2026 Timon Gentzsch

#ifndef UAGENT_INCLUDE_AGENT_SESSION_SEARCH_H_
#define UAGENT_INCLUDE_AGENT_SESSION_SEARCH_H_

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "include/agent/conversation.h"
#include "include/agent/session_store.h"
#include "include/core/json.h"

namespace uagent {

std::optional<Conversation> LoadConversation(const std::string& path,
                                             std::string& error);

struct SessionSearchLimits {
  size_t sessions = 0;     // read at most this many, in the order given
  size_t hits = 0;         // in all
  size_t per_session = 0;  // its newest rows
};

// {hits, scanned, truncated}: truncated when a limit or `cancelled` stopped
// the search early.
json SearchSessions(const std::vector<SessionInfo>& sessions,
                    const std::string& query, SessionSearchLimits limits,
                    const std::function<bool()>& cancelled = {});

}  // namespace uagent
#endif  // UAGENT_INCLUDE_AGENT_SESSION_SEARCH_H_
