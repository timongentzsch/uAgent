import { outgoingStatus, queuedGuidance } from "../shared/message-view.ts";
import type {
  Catalogue,
  Draft,
  ExecutionPhase,
  HostEvent,
  Outgoing,
  Outcome,
  Session,
  Snapshot,
  State,
} from "../shared/types.ts";
import { retainedBackgroundViews, maxHttpExchanges } from "../shared/limits.ts";
import { mergeNodes, placeNode } from "../shared/tree.ts";

// Pure updates; they keep object identity when nothing changed, so views
// skip frames.

export const emptyDraft = (): Draft => ({ text: "", files: [], quotes: [] });
export const hasContent = (draft: Draft) =>
  !!(draft.text || draft.files.length || draft.quotes.length);

// A state frame replaces the session's state. Only checkpoint frames carry
// the view, HTTP log and prompt; the others keep the last ones.
export function stateFrame(
  prior: State | undefined,
  frame: State | undefined,
  phase: ExecutionPhase,
): State {
  return {
    view: prior?.view,
    http: prior?.http,
    ...frame,
    phase,
  };
}

// A checkpoint replaces the view; pages of older history the reader already
// loaded stay in front of it.
export function keepOlderPages(
  previous: Snapshot | undefined,
  latest: Snapshot,
): Snapshot {
  const a = previous?.state?.view,
    b = latest.state?.view;
  if (
    !a ||
    !b ||
    previous?.epoch !== latest.epoch ||
    a.dropped_segments !== b.dropped_segments
  )
    return latest;
  const first = b.before || b.nodes[0]?.sequence;
  if (!first) return latest;
  const older = a.nodes.filter((node) => (node.sequence || 0) < first);
  const nodes = mergeNodes(older, b.nodes);
  if (nodes === b.nodes) return latest;
  return {
    ...latest,
    state: {
      ...latest.state,
      view: { ...b, nodes, before: a.before, more: a.more },
    },
  };
}

export function applySessionEvent(
  current: Snapshot,
  event: HostEvent,
): Snapshot {
  let state = current.state;
  const data = event.data || {};
  if (event.type === "usage.updated") {
    state = { ...(state || {}) };
    if (data.usage) state.usage = data.usage;
    if (data.statistics) state.statistics = data.statistics;
    if (data.context_tokens !== undefined)
      state.context_tokens = data.context_tokens;
  }
  if (event.kind === "turn_status")
    state = {
      ...(state || {}),
      turn_status: event.turn_status,
      phase: event.phase,
    };
  if (event.type === "activities.changed")
    state = { ...(state || {}), activities: data.activities };
  // Each exchange updates in place by id; earlier attempts stay reachable
  // through /http INDEX until the next published state replaces the list.
  if (event.type === "http.exchange" && data.id && data.state) {
    const exchange = {
      ...data,
      id: data.id,
      state: data.state,
      status: typeof data.status === "number" ? data.status : undefined,
    };
    const prior = state?.http || [];
    const at = prior.findIndex((item) => item.id === data.id);
    state = {
      ...(state || {}),
      http:
        at < 0
          ? [...prior, exchange].slice(-maxHttpExchanges)
          : prior.map((item, index) => (index === at ? exchange : item)),
    };
  }
  if (event.type === "config.changed" && data.permissions)
    state = { ...(state || {}), permissions: data.permissions };
  if (event.kind === "node")
    state = {
      ...(state || {}),
      view: {
        ...state?.view,
        nodes: placeNode(state?.view?.nodes || [], event),
      },
    };
  const incoming = Math.max(
    current.metadata?.incoming || 0,
    (event.kind === "node" && event.node?.incoming) || 0,
  );
  const metadata =
    incoming === (current.metadata?.incoming || 0)
      ? current.metadata
      : { ...current.metadata, incoming };
  return {
    ...current,
    metadata,
    state,
    cursor: event.sequence,
  };
}

// A read's rows that restate the held view's keep their objects, so the
// views that show them skip it.
export function keepNodes(
  held: Snapshot | undefined,
  read: Snapshot,
): Snapshot {
  const view = read.state?.view;
  if (view === held?.state?.view) return read;
  const prior = new Map(
    held?.state?.view?.nodes.map((node) => [node.id, node]),
  );
  if (!view || !prior.size) return read;
  const nodes = view.nodes.map((node) => {
    const kept = prior.get(node.id);
    return kept &&
      (kept === node || JSON.stringify(kept) === JSON.stringify(node))
      ? kept
      : node;
  });
  return { ...read, state: { ...read.state, view: { ...view, nodes } } };
}

// One session's catalogue entry changes in place; unchanged entries keep
// the catalogue's identity, so the shell skips the frame.
export function patchCatalogue(
  prior: Catalogue,
  id: string,
  change: (item: Session) => Session,
): Catalogue {
  let changed = false;
  const sessions = prior.sessions.map((item) => {
    if (item.id !== id) return item;
    const next = change(item);
    changed ||= next !== item;
    return next;
  });
  return changed ? { ...prior, sessions } : prior;
}

function sameFields(a: object, b: object) {
  const keys = Object.keys(a);
  return (
    keys.length === Object.keys(b).length &&
    keys.every(
      (key) =>
        (a as Record<string, unknown>)[key] ===
        (b as Record<string, unknown>)[key],
    )
  );
}

const sameActivities = (
  a: Session["activities"] = [],
  b: Session["activities"] = [],
) =>
  a.length === b.length && a.every((item, index) => sameFields(item, b[index]));

// A repeat of the activities it has keeps the session's identity.
export function withActivities(
  item: Session,
  activities: Session["activities"],
): Session {
  return sameActivities(item.activities, activities)
    ? item
    : { ...item, activities };
}

// A frame that restates a session unchanged keeps its identity, so what
// reads the session skips the frame.
export function keptSession(prior: Session | undefined, next: Session) {
  if (!prior) return next;
  const { activities: before, ...rest } = prior;
  const { activities: after, ...fields } = next;
  return sameFields(rest, fields) && sameActivities(before, after)
    ? prior
    : next;
}

// A session's count of arrivals only rises.
export function raiseIncoming(item: Session, incoming: number): Session {
  return (item.incoming || 0) < incoming ? { ...item, incoming } : item;
}

// Receipts acknowledge commands; only the transcript consumes queued guidance.
export function outgoingAfter(item: Outgoing, outcome: Outcome) {
  if (outcome.unknown) return outgoingStatus.unconfirmed;
  if (!outcome.pending && !outcome.accepted) return outgoingStatus.refused;
  if (queuedGuidance(item)) return item.status;
  return outcome.pending ? outgoingStatus.awaiting : outgoingStatus.sent;
}

// Drops this device's messages that a view now shows as the host's own, in
// the frame that draws that view, so the row is never missing.
export function confirmOutgoing(
  items: Outgoing[],
  views: Record<string, Snapshot>,
): Outgoing[] {
  const kept = items.filter(
    (item) =>
      !views[item.session_id]?.state?.view?.nodes.some(
        (node) => node.request_id === item.request_id,
      ),
  );
  return kept.length === items.length ? items : kept;
}

export function isIncoming(event: HostEvent) {
  return (
    event.type === "activity.completed" ||
    (event.kind === "node" &&
      (!!event.append?.text ||
        event.node?.role === "assistant" ||
        event.node?.kind === "notice"))
  );
}

// The selected history and a bounded number of active views stay, so
// browsing saved sessions does not accumulate full transcripts.
export function retainedViews(
  views: Record<string, Snapshot>,
  selected: string,
  watched: string[] = [],
): Record<string, Snapshot> {
  const pinned = new Set([selected, ...watched]);
  const recent = Object.entries(views)
    .filter(([id]) => !pinned.has(id))
    .slice(-retainedBackgroundViews);
  return Object.fromEntries([
    ...recent,
    ...Object.entries(views).filter(([id]) => pinned.has(id)),
  ]);
}
