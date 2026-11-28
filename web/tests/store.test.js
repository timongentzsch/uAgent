import { test } from "node:test";
import assert from "node:assert/strict";
import {
  applySessionEvent,
  confirmOutgoing,
  keepOlderPages,
  patchCatalogue,
  raiseIncoming,
  stateFrame,
  withActivities,
  keptSession,
} from "../src/state/store.ts";
import { api, command, receiveOutcome, hostApi } from "../src/state/api.ts";
import { stored } from "../src/shared/storage.ts";
import { maxHttpExchanges } from "../src/shared/limits.ts";
import {
  renderMarkdown,
  renderMarkdownBlocks,
  safeURL,
} from "../src/shared/markdown.ts";

test("a watched side view streams beside the selected view and unpins on close", async () => {
  const { snapshotStore } = await import("../src/state/snapshot-store.ts");
  const { retainedViews } = await import("../src/state/store.ts");
  const store = snapshotStore();
  const first = store.watch("side"),
    second = store.watch("side");
  assert.equal(store.watches("side"), true);
  first();
  assert.equal(store.watches("side"), true);
  const views = Object.fromEntries(
    ["side", "main", "w1", "w2", "w3", "w4", "w5"].map((id) => [
      id,
      { cursor: 0 },
    ]),
  );
  assert.ok(retainedViews(views, "main", store.watching()).side);
  second();
  assert.equal(store.watches("side"), false);
  assert.equal(retainedViews(views, "main", store.watching()).side, undefined);
});

test("rendering escapes HTML and never loads remote images", async () => {
  const html = await renderMarkdown(
    "<img src=x onerror=alert(1)>\n\n![private](https://tracker.example/a)\n\n[bad](javascript:alert(1))",
  );
  assert.ok(!html.includes("<img"));
  assert.ok(!html.includes('href="javascript:'));
  assert.ok(html.includes("&lt;img"));
  assert.ok(html.includes("[image: private]"));
  for (const url of [
    "javascript:x",
    "data:text/html,x",
    "file:///etc/passwd",
    "//evil.example",
  ])
    assert.equal(safeURL(url), false);
  for (const url of [
    "https://example.com",
    "mailto:me@example.com",
    "/relative",
    "#anchor",
  ])
    assert.equal(safeURL(url), true);
});

test("only Markdown code blocks receive copy controls", async () => {
  const source =
    "Prose with `inline code`.\n\n    indented <code> & spaces\n\n```text\nfenced <code> & spaces\n```";
  const blocks = await renderMarkdownBlocks(source);
  const html = blocks.map((block) => block.html).join("");
  assert.equal(blocks.filter((block) => block.code).length, 2);
  assert.equal((html.match(/class="code-copy"/g) || []).length, 0);
  assert.equal(html, await renderMarkdown(source));
  assert.ok(html.includes("<p>Prose with <code>inline code</code>.</p>"));
  assert.ok(html.includes("indented &lt;code&gt; &amp; spaces\n</code>"));
  assert.ok(html.includes("fenced &lt;code&gt; &amp; spaces\n</code>"));
});

test("a pending receipt remains pending and SSE may acknowledge before HTTP", async () => {
  const original = globalThis.fetch;
  globalThis.fetch = async () => {
    receiveOutcome({
      request_id: "a".repeat(32),
      accepted: true,
      pending: true,
    });
    receiveOutcome({
      request_id: "a".repeat(32),
      accepted: true,
      result: { ok: true },
    });
    return { ok: true, json: async () => ({ accepted: true, pending: true }) };
  };
  try {
    assert.equal((await api("/api/command", {})).pending, true);
    assert.deepEqual(
      (await command("model", null, { request_id: "a".repeat(32) })).result,
      { ok: true },
    );
  } finally {
    globalThis.fetch = original;
  }
});

test("corrupt browser preferences fall back without breaking the app", () => {
  for (const value of ["{", "null", '"wrong"', "[]"])
    assert.deepEqual(
      stored("sizes", { display: 100 }, undefined, {
        where: { getItem: () => value },
      }).read(),
      { display: 100 },
    );
});

test("the list leaves out empty conversations that are neither open nor busy", async () => {
  const { shownSessions } = await import("../src/state/attention.ts");
  const sessions = [
    { id: "said", turns: 2 },
    { id: "empty", turns: 0 },
    { id: "open", turns: 0 },
    { id: "working", turns: 0, turn_active: true },
    { id: "asking", turns: 0, needs_you: true },
    { id: "agent", turns: 0, parent: "said" },
    { id: "unknown" },
  ];
  assert.deepEqual(
    shownSessions(sessions, "open").map((item) => item.id),
    ["said", "open", "working", "asking", "unknown"],
  );
});

test("saved-history browsing retains the selected view and four recent views", async () => {
  const { retainedViews } = await import("../src/state/store.ts");
  const views = Object.fromEntries(
    Array.from({ length: 100 }, (_, index) => [
      String(index),
      { metadata: { status: "saved" } },
    ]),
  );
  views.active = { metadata: { status: "running", generation: "one" } };
  views.crashed = { metadata: { status: "interrupted", generation: "old" } };
  assert.deepEqual(Object.keys(retainedViews(views, "42")).sort(), [
    "42",
    "98",
    "99",
    "active",
    "crashed",
  ]);
});

test("live context replaces the estimate without accumulating billing tokens", () => {
  const nodes = [{ id: "stable", kind: "assistant", text: "unchanged" }];
  const view = { nodes };
  const current = {
    state: { context_tokens: 1000, usage: { cost: 0.01 }, view },
  };
  const growing = applySessionEvent(current, {
    kind: "event",
    type: "usage.updated",
    data: { context_tokens: 2400, usage: { cost: 0.01 } },
  });
  assert.equal(growing.state.context_tokens, 2400);
  assert.equal(growing.state.usage.cost, 0.01);
  assert.equal(growing.state.view, view);
  assert.equal(growing.state.view.nodes, nodes);
  const compacted = applySessionEvent(growing, {
    kind: "event",
    type: "usage.updated",
    data: { context_tokens: 0 },
  });
  assert.equal(compacted.state.context_tokens, 0);
  assert.equal(current.state.context_tokens, 1000);
});

test("HTTP exchanges update in place by id and stay bounded", () => {
  const exchange = (id, state) => ({
    kind: "event",
    type: "http.exchange",
    data: { id, state },
  });
  let current = applySessionEvent({}, exchange("a", "pending"));
  current = applySessionEvent(current, exchange("b", "pending"));
  current = applySessionEvent(current, exchange("a", "done"));
  assert.deepEqual(
    current.state.http.map((item) => [item.id, item.state]),
    [
      ["a", "done"],
      ["b", "pending"],
    ],
  );
  for (let index = 0; index <= maxHttpExchanges; index++)
    current = applySessionEvent(current, exchange(`n${index}`, "done"));
  assert.equal(current.state.http.length, maxHttpExchanges);
  assert.equal(current.state.http.at(-1).id, `n${maxHttpExchanges}`);
});

test("a retained arrival preserves older pages explicitly loaded by the user", () => {
  const nodes = Array.from({ length: 400 }, (_, sequence) => ({
    id: `m-${sequence}`,
    parent: null,
    sequence,
    kind: "turn",
    body: { kind: "text", text: "retained" },
  }));
  const current = {
    metadata: { incoming: 0 },
    state: { view: { nodes } },
    cursor: 400,
  };
  const next = applySessionEvent(current, {
    kind: "node",
    sequence: 401,
    node: {
      id: "m-400",
      parent: null,
      sequence: 400,
      kind: "message",
      role: "assistant",
      body: { kind: "markdown", text: "new" },
    },
  });
  assert.equal(next.state.view.nodes.length, 401);
  assert.equal(next.state.view.nodes[0], nodes[0]);
  assert.equal(next.state.view.nodes.at(-1).body.text, "new");
  const reply = (text) => ({
    id: "m-400",
    parent: null,
    sequence: 400,
    kind: "message",
    role: "assistant",
    body: { kind: "markdown", text },
  });
  const checkpoint = keepOlderPages(next, {
    ...next,
    state: { view: { nodes: [reply("x")], before: 400 } },
  });
  assert.equal(checkpoint.state.view.nodes.length, 401);
  assert.equal(checkpoint.state.view.nodes.at(-1).body.text, "x");
});

test("node patches rebuild the host's view", () => {
  const patch = (value) => ({ kind: "node", ...value });
  const reply = { id: "r", parent: "m-1", kind: "message", role: "assistant" };
  const call = { id: "t-a", parent: "w-m-1", kind: "call" };
  let snapshot = { cursor: 0, metadata: {}, state: { view: { nodes: [] } } };
  for (const value of [
    patch({ node: { ...reply, streaming: true } }),
    // Thinking comes before the reply's first text.
    patch({
      node: {
        id: "r:thinking",
        parent: "w-m-1",
        kind: "thinking",
        body: { kind: "text", text: "wh" },
      },
    }),
    patch({ id: "r:thinking", append: { text: "y" } }),
    patch({
      node: {
        ...reply,
        streaming: true,
        body: { kind: "markdown", text: "Hello" },
      },
    }),
    patch({ id: "r", append: { text: " world" } }),
    patch({ id: "r", set: { streaming: false } }),
    patch({ node: { id: "w-m-1", parent: "m-1", kind: "work" } }),
    patch({ node: { ...call, state: "running" } }),
    patch({
      node: { ...call, state: "ok", body: { kind: "text", text: "out" } },
    }),
    patch({ node: { id: "t-b", parent: "w-m-1", kind: "call" } }),
    patch({ node: { id: "m-1", parent: null, sequence: 1, kind: "turn" } }),
    patch({ id: "missing", append: { text: "dropped" } }),
  ])
    snapshot = applySessionEvent(snapshot, value);
  const nodes = snapshot.state.view.nodes;
  assert.deepEqual(
    nodes.map((node) => node.id),
    ["m-1", "r", "w-m-1", "r:thinking", "t-a", "t-b"],
  );
  assert.equal(nodes[1].body.text, "Hello world");
  assert.equal(nodes[1].streaming, false);
  assert.equal(nodes[3].body.text, "why");
  assert.equal(nodes[4].state, "ok");
  assert.equal(nodes[4].body.text, "out");
  const retained = applySessionEvent(snapshot, {
    kind: "node",
    node: { id: "m-0", parent: null, sequence: 0, kind: "turn" },
  });
  assert.equal(retained.state.view.nodes[0].id, "m-0");
});

// The shell re-renders on identity, so an update that changes nothing must
// hand back the very object it was given.
test("a catalogue update that changes nothing keeps the catalogue's identity", () => {
  const a = { id: "a", incoming: 2, activities: [{ id: "1" }] };
  const b = { id: "b" };
  const catalogue = { sessions: [a, b], devices: [], capabilities: {} };
  const raise = (to) =>
    patchCatalogue(catalogue, "a", (item) => raiseIncoming(item, to));
  assert.equal(raise(2), catalogue);
  assert.equal(raise(1), catalogue);
  const raised = raise(3);
  assert.equal(raised.sessions[0].incoming, 3);
  assert.equal(raised.sessions[1], b);
  assert.equal(raised.devices, catalogue.devices);
  const activities = (value) =>
    patchCatalogue(catalogue, "a", (item) => withActivities(item, value));
  assert.equal(activities([{ id: "1" }]), catalogue);
  assert.deepEqual(activities([]).sessions[0].activities, []);
  // A state frame's metadata, the same but for its objects.
  assert.equal(keptSession(a, { ...a, activities: [{ id: "1" }] }), a);
  const working = { ...a, turn_status: "Reading" };
  assert.equal(keptSession(a, working), working);
  assert.equal(
    patchCatalogue(catalogue, "missing", () => ({ id: "missing" })),
    catalogue,
  );
});

test("a view that shows the host's row removes the outgoing one, and only that", () => {
  const outgoing = [
    { session_id: "s", request_id: "r1" },
    { session_id: "s", request_id: "r2" },
    { session_id: "t", request_id: "r1" },
  ];
  const views = {
    s: { state: { view: { nodes: [{ request_id: "r1" }, {}] } } },
  };
  assert.deepEqual(confirmOutgoing(outgoing, views), outgoing.slice(1));
  assert.equal(confirmOutgoing(outgoing, {}), outgoing);
});

test("closing a view aborts its pending command wait", async () => {
  const original = globalThis.fetch;
  globalThis.fetch = async () => ({
    ok: true,
    json: async () => ({ accepted: true, pending: true }),
  });
  try {
    const controller = new AbortController();
    const pending = command(
      "activity",
      null,
      { operation: "inspect" },
      { signal: controller.signal },
    );
    await Promise.resolve();
    controller.abort();
    await assert.rejects(pending, { name: "AbortError" });
  } finally {
    globalThis.fetch = original;
  }
});

test("a turn-status event sets the phase and its caption", () => {
  const next = applySessionEvent(
    { cursor: 0, metadata: { id: "s" } },
    {
      kind: "turn_status",
      phase: "tool",
      turn_status: "Running · Checking tests",
    },
  );
  assert.equal(next.state.phase, "tool");
  assert.equal(next.state.turn_status, "Running · Checking tests");
});

test("a state frame without the view keeps the last view and HTTP log", () => {
  const view = { nodes: [{ id: "a", kind: "user", text: "hi" }] };
  const http = [{ id: "h", state: "done" }];
  const prior = { phase: "idle", view, http, turns: 1 };
  assert.deepEqual(stateFrame(prior, { turns: 2 }, "model"), {
    view,
    http,
    turns: 2,
    phase: "model",
  });
  const next = { nodes: [] };
  const checkpoint = stateFrame(prior, { view: next, http: [] }, "idle");
  assert.equal(checkpoint.view, next);
  assert.deepEqual(checkpoint.http, []);
});

// A host without a browser: its state is plain values the setters update.
async function eventHost(snapshot) {
  const { snapshotStore } = await import("../src/state/snapshot-store.ts");
  const { applyEvent } = await import("../src/state/apply-event.ts");
  const update = (key) => (next) =>
    (host.state[key] =
      typeof next === "function" ? next(host.state[key]) : next);
  const host = {
    state: {
      catalogue: {
        sessions: [snapshot.metadata],
        devices: [],
        capabilities: {},
      },
      outgoing: [],
      unread: new Set(),
    },
    live: { current: { [snapshot.metadata.id]: snapshot } },
    snapshots: snapshotStore(),
    selection: { current: snapshot.metadata.id },
    reading: { current: true },
    notifications: { current: false },
    subscribed: { current: false },
    localRequests: { current: new Set() },
    flush: { current: () => {} },
    setManagementVersion: () => {},
    setDetail: () => {},
    setCatalogue: update("catalogue"),
    patchSession: (id, change) =>
      update("catalogue")((prior) => patchCatalogue(prior, id, change)),
    upsertSession: () => {},
    setUnread: update("unread"),
    settleOutgoing: () => false,
    forget: () => {},
    refresh: () => {},
    report: (error) => {
      throw error;
    },
    onResult: () => {},
  };
  return { host, apply: (event) => applyEvent(event, host) };
}

test("a state frame that restates its session keeps the session's object", async () => {
  const metadata = { id: "s", generation: "g", turn_status: "Ready" };
  const { host, apply } = await eventHost({
    epoch: "e",
    cursor: 1,
    metadata,
    state: { phase: "idle" },
  });
  const frame = (sequence, turnStatus) => ({
    kind: "state",
    epoch: "e",
    sequence,
    session_id: "s",
    generation: "g",
    phase: "working",
    state: { phase: "working" },
    metadata: { ...metadata, turn_status: turnStatus },
  });
  apply(frame(2, "Ready"));
  assert.equal(host.live.current.s.metadata, metadata);
  assert.equal(host.state.catalogue.sessions[0], metadata);
  assert.equal(host.live.current.s.state.phase, "working");
  // An event the snapshot already holds changes nothing.
  apply(frame(2, "Reading"));
  assert.equal(host.state.catalogue.sessions[0], metadata);
  apply(frame(3, "Reading"));
  assert.equal(host.state.catalogue.sessions[0].turn_status, "Reading");
});

test("a checkpoint that restates the transcript keeps its rows' objects", async () => {
  const metadata = { id: "s", generation: "g" };
  const said = { id: "a", kind: "user", text: "hi", sequence: 1 };
  const { host, apply } = await eventHost({
    epoch: "e",
    cursor: 1,
    metadata,
    state: { phase: "idle", view: { nodes: [said] } },
  });
  apply({
    kind: "state",
    epoch: "e",
    sequence: 2,
    session_id: "s",
    generation: "g",
    phase: "idle",
    state: {
      phase: "idle",
      view: {
        nodes: [
          { ...said },
          { id: "b", kind: "assistant", text: "hello", sequence: 2 },
        ],
      },
    },
    metadata,
  });
  const [kept, added] = host.live.current.s.state.view.nodes;
  assert.equal(kept, said);
  assert.equal(added.text, "hello");
});

test("a moved conversation keeps its id and is read again", async () => {
  const metadata = { id: "s", generation: "g" };
  const { host, apply } = await eventHost({
    epoch: "e",
    cursor: 1,
    metadata,
    state: { phase: "idle" },
  });
  const calls = [];
  host.refresh = () => calls.push("refresh");
  host.forget = (id) => calls.push(`forget ${id}`);
  apply({
    kind: "moved",
    epoch: "e",
    sequence: 2,
    session_id: "s",
    generation: "",
  });
  assert.deepEqual(calls, ["refresh"]);
  assert.equal(host.selection.current, "s");
  assert.equal(host.state.catalogue.sessions[0], metadata);
});

test("receipts retain queued guidance until the transcript consumes it", async () => {
  const { outgoingAfter } = await import("../src/state/store.ts");
  const { outgoingStatus: status } = await import(
    "../src/shared/message-view.ts"
  );
  for (const prior of Object.values(status)) {
    const item = { status: prior };
    const queued = prior === status.guidance || prior === status.next;
    assert.equal(
      outgoingAfter(item, { unknown: true, pending: true, accepted: true }),
      status.unconfirmed,
    );
    assert.equal(
      outgoingAfter(item, { pending: true, accepted: false }),
      queued ? prior : status.awaiting,
    );
    assert.equal(
      outgoingAfter(item, { accepted: true }),
      queued ? prior : status.sent,
    );
    assert.equal(outgoingAfter(item, { accepted: false }), status.refused);
    assert.equal(outgoingAfter(item, {}), status.refused);
  }
});

test("host clients share the main receipt stream without retargeting delayed commands", async () => {
  const original = globalThis.fetch;
  const requests = [];
  globalThis.fetch = async (path, options) => {
    requests.push({ path, body: JSON.parse(options.body) });
    return new Response(JSON.stringify({ accepted: true, pending: true }), {
      status: 200,
    });
  };
  try {
    const a = hostApi("a"),
      b = hostApi("b");
    assert.equal(a, hostApi("a"));
    assert.notEqual(a, b);
    const first = a.command(
      "rename",
      { id: "same", generation: "g" },
      { title: "A", request_id: "same-request" },
    );
    const second = b.command(
      "rename",
      { id: "same", generation: "g" },
      { title: "B", request_id: "second-request" },
    );
    assert.equal(
      receiveOutcome({ request_id: "second-request", accepted: true }),
      true,
    );
    await second;
    assert.equal(
      receiveOutcome({ request_id: "same-request", accepted: true }),
      true,
    );
    await first;
    const later = a.command;
    const delayed = later("create", null, {
      cwd: "/project",
      request_id: "later",
    });
    receiveOutcome({ request_id: "later", accepted: true });
    await delayed;
    const remote = b.command("create", null, {
      cwd: "/project",
      request_id: "remote",
    });
    receiveOutcome({ request_id: "remote", accepted: true });
    await remote;
    assert.deepEqual(
      requests.map(({ path }) => path),
      Array(4).fill("/api/command"),
    );
    assert.deepEqual(
      requests.map(({ body }) => body.host),
      [undefined, undefined, "a", "b"],
    );
    assert.deepEqual(
      requests.slice(0, 2).map(({ body }) => body.session_id),
      ["same", "same"],
    );
    assert.equal(
      b.routes.folder("/some folder"),
      "/api/folder?path=%2Fsome%20folder&host=b",
    );
    assert.equal(
      b.routes.folders("/some folder"),
      "/api/folders?path=%2Fsome%20folder&host=b",
    );
    assert.equal(b.routes.hostPing("a/b"), "/api/hosts/a%2Fb/ping");
  } finally {
    globalThis.fetch = original;
  }
});
