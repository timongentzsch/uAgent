import type { ComponentChildren } from "preact";
import type {
  Activity,
  Catalogue,
  InspectorTarget,
  Node,
  Outgoing,
  Session,
  Snapshot,
  Space,
  View,
  SlashCommand,
} from "../shared/types.ts";
import { queuedGuidance } from "../shared/message-view.ts";
import { useCallback, useMemo, useState } from "preact/hooks";
import { useApi } from "../state/api.ts";
import { useConversation, useHostContext } from "../state/host-context.ts";
import { Button, Mark } from "../shared/ui.tsx";
import {
  HomeLists,
  type Redirect,
  Suggestion,
} from "../features/filing/filing.tsx";
import { ChevronDown, Gauge, LayoutGrid } from "lucide-preact";
import "../shared/model-control.css";
import { StartField } from "../shared/start-field.tsx";
import { SheetButton } from "../shared/sheet.tsx";
import ModelPicker from "../shared/model-picker.tsx";
import { FreeStart, freeStartId, useProvider } from "./free-start.tsx";
import type { ModelChoice } from "./use-places.tsx";
import { keysOf } from "../shared/shortcuts.ts";
import Composer from "../features/composer/composer.tsx";
import { SideLayout } from "../shared/side-pane.tsx";
import Chat, { prepareHistoryNodes } from "../features/chat/chat.tsx";
import { FindBar, type FindRequest } from "../features/chat/find-bar.tsx";
import { AgentSessions, useAgents } from "../features/chat/agent-sessions.tsx";
import { MessageActions } from "../features/chat/message-actions.ts";
import { LiveActivities } from "../state/live-activities.ts";
import { useTranscriptHistory } from "../state/use-transcript-history.ts";
import { useSnapshots } from "../state/snapshot-store.ts";
import { keepFirst, mergeNodes } from "../shared/tree.ts";
import { maxHistoryNodes } from "../shared/limits.ts";
import { isAgent } from "../state/attention.ts";
import { useLatest } from "../shared/use-latest.ts";
import SideChats, {
  SideChatMenu,
  sideNodes,
} from "../features/chat/side-answer.tsx";
import { SelectionActions } from "../features/chat/selection-actions.tsx";
import type { useSideConversations } from "./use-side-conversations.ts";

// Empty lists, so an idle context value or prop never changes identity.
const NO_NODES: Node[] = [];
const NO_ACTIVITIES: Activity[] = [];
const NO_COMMANDS: SlashCommand[] = [];
const NO_SPACES: Space[] = [];
export const startFieldId = "start-field";

// The host's view, then this device's messages it has not confirmed yet.
export function transcriptNodes(
  view: View | undefined,
  outgoing: Outgoing[],
  selected: string,
): Node[] {
  const nodes = view?.nodes ?? NO_NODES;
  if (!outgoing.length) return nodes;
  const unconfirmed = outgoing.filter(
    (item) =>
      item.session_id === selected &&
      !nodes.some((node) => node.request_id === item.request_id),
  );
  return unconfirmed.length ? [...nodes, ...unconfirmed] : nodes;
}

export const isBrowsing = (snapshot?: Snapshot) =>
  !!snapshot?.state?.view?.nodes.some(
    (node) =>
      node.state === "running" &&
      !!node.input?.some(
        (part) => part.kind === "link" && part.to === "browser",
      ),
  );

// A quiet row for each side chat summing itself up for the conversation,
// until its summary has arrived here.
function useSumming(sides: Session[], nodes: Node[]) {
  const shown = useMemo(() => {
    // The transcript's times are to the second; what it holds may start
    // after the summary came.
    const held = Date.parse(nodes.find((node) => node.time)?.time || "");
    const arrived = (item: Session) => {
      const since = Math.floor((item.side?.merged?.at ?? 0) / 1000) * 1000;
      return (
        held > since ||
        nodes.some(
          (node) =>
            node.agent?.session === item.id &&
            node.agent.outcome === "merged" &&
            Date.parse(node.time || "") >= since,
        )
      );
    };
    return sides.filter(
      (item) => item.merging || (item.side?.merged && !arrived(item)),
    );
  }, [sides, nodes]);
  const key = shown.map((item) => `${item.id}\n${item.title}`).join("\n");
  // biome-ignore lint/correctness/useExhaustiveDependencies: the same rows while the same side chats sum up
  return useMemo(
    (): Node[] =>
      shown.map((item) => ({
        id: `summing-${item.id}`,
        parent: null,
        kind: "work",
        state: "running",
        headline: {
          verb: "Side chat",
          target: `“${item.title || "Side chat"}” is summing up`,
        },
      })),
    [key],
  );
}

// The one surface that reads the selected conversation's snapshot. It stays
// mounted on the other pages, so the transcript history keeps its place.
export default function ChatPage({
  active,
  historyKey,
  selected,
  session,
  opening,
  catalogue,
  outgoing,
  loadError,
  newPlace,
  start,
  openList,
  redirect,
  updateView,
  choose,
  side,
  sideColumn,
  quote,
  actions,
  setInspector,
  files,
  find,
  closeFind,
}: {
  active: boolean;
  historyKey: string;
  selected: string;
  session?: Session;
  opening: boolean;
  catalogue: Catalogue;
  outgoing: Outgoing[];
  loadError: unknown;
  newPlace: (
    place: "conversation" | "workspace" | "folder",
    text?: string,
  ) => void;
  start: (
    text: string,
    model?: ModelChoice,
    files?: File[],
  ) => Promise<unknown>;
  // On a narrow screen: opens the list of every conversation.
  openList?: () => void;
  redirect: Redirect;
  updateView: (id: string, update: (snapshot: Snapshot) => Snapshot) => void;
  choose: (id: string) => Promise<void>;
  side: ReturnType<typeof useSideConversations>;
  // The side chats have a column beside the chat; else they sit under it.
  sideColumn: boolean;
  // Adds a quote to the conversation's draft.
  quote?: (text: string) => void;
  actions: MessageActions;
  setInspector: (target: InspectorTarget | null) => void;
  files?: ComponentChildren;
  find: FindRequest | null;
  closeFind: () => void;
}) {
  const { api, routes } = useApi();
  const { store, online, report, load, setModal } = useHostContext();
  // The model picked on the home screen for the conversation it starts.
  const [model, setModel] = useState<ModelChoice>();
  const { setFollowing, drafts, setDraft, submit } = useConversation();
  const snapshot = useSnapshots(store, (all) => all[selected], active);
  const view = snapshot?.state?.view;
  const allNodes = useMemo(
    () => transcriptNodes(view, outgoing, selected),
    [view, outgoing, selected],
  );
  // Queued guidance shows beside the composer, not in the transcript.
  const queued = useMemo(
    () =>
      outgoing.filter(
        (item) => item.session_id === selected && queuedGuidance(item),
      ),
    [outgoing, selected],
  );
  // A side chat's page starts where it was asked, as its tab does.
  const request = session?.side?.request;
  const summing = useSumming(side.list, allNodes);
  const nodes = useMemo(() => {
    const own = queued.length
      ? allNodes.filter((node) => !queuedGuidance(node))
      : allNodes;
    return request
      ? sideNodes(own, request, view?.more, session?.merging)
      : summing.length
        ? [...own, ...summing]
        : own;
  }, [allNodes, queued, request, view?.more, session?.merging, summing]);
  // The hook owns scroll restore per session: no pin-on-select here.
  const {
    scroller: transcript,
    attachScroller,
    attachContent,
    jumpToLatest,
    preserveWhile,
    reveal,
    unseen,
  } = useTranscriptHistory(setFollowing, historyKey, nodes);
  // The transcript hook keeps the visible node in place; this only loads data.
  const more = view?.more && !(request && nodes[0]?.request_id === request);
  const before = view?.before;
  const older = useCallback(async () => {
    if (!more || !transcript.current) return;
    const id = selected;
    const value = await api<Snapshot>(routes.session(id, `before=${before}`));
    await prepareHistoryNodes(value.state?.view?.nodes || []);
    updateView(id, (current) => {
      if (
        !value.state?.view ||
        !current.state?.view ||
        current.epoch !== value.epoch ||
        current.metadata.generation !== value.metadata.generation ||
        current.state?.view?.before !== before
      )
        return current;
      return {
        ...current,
        state: {
          ...current.state,
          view: {
            ...value.state.view,
            nodes: keepFirst(
              mergeNodes(value.state.view.nodes, current.state.view.nodes),
              maxHistoryNodes,
            ),
          },
        },
      };
    });
  }, [more, before, selected, updateView, transcript, routes.session, api]);
  const send = useCallback(
    (event: Event, queue?: boolean) => submit(event, jumpToLatest, queue),
    [submit, jumpToLatest],
  );
  // jumpToLatest is idempotent and load() dedupes in flight, so rapid presses
  // cost one pin and one fetch.
  const jump = useCallback(() => {
    jumpToLatest();
    load(selected).catch(report);
  }, [jumpToLatest, load, selected, report]);
  const openBrowser = useCallback(
    () => setModal({ type: "browser", handoff: true }),
    [setModal],
  );
  const sessions = catalogue.sessions;
  const agents = useMemo(
    () => sessions.filter((item) => item.parent === selected && isAgent(item)),
    [sessions, selected],
  );
  // Its side chats too, so a merged one's row knows whether it still exists.
  const children = useMemo(
    () =>
      sessions.filter(
        (item) => item.parent === selected || item.side?.parent === selected,
      ),
    [sessions, selected],
  );
  const agentSessions = useAgents(children, session?.parent, nodes);
  const latest = useLatest({ side, sideColumn, quote });
  const { list: sideList, starting } = side;
  const showSide = useCallback(
    (id: string) => {
      const { side, sideColumn } = latest.current;
      if (sideColumn) side.show(id);
      else void choose(id);
    },
    [choose, latest],
  );
  const detachSide = useCallback(
    async (item: Session) => {
      await latest.current.side.detach(item);
      await choose(item.id);
    },
    [choose, latest],
  );
  const sideRows = useMemo(
    () => ({
      list: sideList,
      starting,
      open: showSide,
      menu: (item: Session) => (
        <SideChatMenu
          label={`Menu for ${item.title || "Side chat"}`}
          session={item}
          detach={detachSide}
        />
      ),
    }),
    [sideList, starting, showSide, detachSide],
  );
  // A message that opens a side chat shows it as a row of the list does.
  const messageActions = useMemo(
    () => ({
      ...actions,
      open: (id: string) =>
        latest.current.side.list.some((item) => item.id === id)
          ? showSide(id)
          : actions.open?.(id),
    }),
    [actions, showSide, latest],
  );
  // The composer keeps its place above the input for a selection's actions,
  // so Jump to latest stays clear of them.
  const selecting = !!quote;
  const sideAsked = !!side.asking;
  const selection = useMemo(
    () =>
      selecting && (
        <SelectionActions
          asking={sideAsked}
          ask={(quote, to) => latest.current.side.quote(quote, to)}
          add={(text) => latest.current.quote?.(text)}
        />
      ),
    [selecting, sideAsked, latest],
  );
  const open = useCallback((id: string) => void choose(id), [choose]);
  const provider = useProvider(active && !session && !opening);
  if (!active) return null;

  const stop = snapshot?.state?.stop;
  const stopped =
    stop &&
    stop.reason !== "completed" &&
    !session?.turn_active &&
    !snapshot?.pending &&
    !nodes.at(-1)?.id.startsWith("outgoing-")
      ? stop.reason
      : undefined;
  // A linked conversation the list does not name yet is drawn as a placeholder.
  const shown =
    session ?? (opening ? { id: selected, generation: "placeholder" } : null);
  // No room for the side chats' column: the input asks, and a side chat is
  // a page of its own.
  const asking =
    !sideColumn && side.asking && !side.asking.to ? side.asking : undefined;
  const askSide = (event: Event) => {
    event.preventDefault();
    const draft = drafts.get()[selected];
    const question = draft?.text.trim();
    if (!question || !session || !asking) return;
    setDraft({ ...draft, text: "" });
    side.cancel();
    void side.ask(session, question, asking.quote).then((id) => {
      if (id) return choose(id);
    });
  };
  const composerFor = (item: Session) => (
    <Composer
      key={item.id}
      session={item}
      queued={queued}
      recall={actions.recall}
      insert={actions.insert}
      commands={catalogue.commands || NO_COMMANDS}
      state={snapshot?.state}
      pending={snapshot?.pending}
      sides={sideRows}
      above={selection}
      submit={asking ? askSide : send}
      asking={asking && { quote: asking.quote, cancel: side.cancel }}
      unseen={unseen}
      jump={jump}
      openInspector={setInspector}
      openBrowser={openBrowser}
      stopped={stopped}
      resume={actions.resume}
      agents={agents}
      reports={agentSessions.reports}
      choose={open}
    />
  );
  // Its only message, while its first turn has changed no file yet.
  const asked = nodes.filter((node) => node.kind === "turn");
  const first =
    session?.turn_active &&
    asked.length === 1 &&
    !nodes.some((node) => node.kind === "work" && node.result?.edited)
      ? asked[0].body?.text || ""
      : "";
  const sideChats = !!session && side.column && (
    <SideChats
      sides={side.sides}
      shown={side.shown}
      asking={side.asking}
      sessions={catalogue.sessions}
      choose={choose}
      show={side.show}
      hide={side.hide}
      toggle={side.toggle}
      cancel={side.cancel}
      unquote={() => side.quote("")}
      ask={(question, quote) => {
        void side.ask(session, question, quote);
        side.cancel();
      }}
      detach={detachSide}
    />
  );
  return shown ? (
    <SideLayout
      panes={[
        sideColumn && sideChats
          ? {
              name: "side",
              label: "Resize the side chats",
              content: sideChats,
            }
          : undefined,
        files
          ? { name: "files", label: "Resize the files", content: files }
          : undefined,
      ]}
    >
      {find?.session === selected && (
        <FindBar
          key={`${selected}:${find.at}`}
          request={find}
          view={view}
          nodes={nodes}
          root={transcript}
          older={() => preserveWhile(older)}
          reveal={reveal}
          close={closeFind}
        />
      )}
      {/* Remounted per session: a stale surface's queued scrolls can never
        rewrite the live one. */}
      <LiveActivities.Provider
        value={snapshot?.state?.activities || NO_ACTIVITIES}
      >
        <MessageActions.Provider value={messageActions}>
          <AgentSessions.Provider value={agentSessions}>
            <Chat
              key={selected}
              attachScroller={attachScroller}
              attachContent={attachContent}
              preserveWhile={preserveWhile}
              selected={selected}
              snapshot={snapshot}
              loadError={loadError}
              nodes={nodes}
              session={shown}
              older={older}
            />
          </AgentSessions.Provider>
        </MessageActions.Provider>
      </LiveActivities.Provider>
      {session && (
        <Suggestion
          key={session.id}
          session={session}
          sessions={catalogue.sessions}
          spaces={catalogue.spaces || NO_SPACES}
          first={first}
          redirect={redirect}
        />
      )}
      {composerFor(shown)}
    </SideLayout>
  ) : (
    <div class="home">
      {/* raw: the home screen's heading, a block and not a bar. */}
      <header class="home-head">
        <Mark className="cursor-mark" />
        <h1>What are we working on?</h1>
      </header>
      <FreeStart online={online} provider={provider} />
      <div class="home-start">
        <StartField
          id={startFieldId}
          label="Start a conversation"
          placeholder="Ask, or describe the work…"
          disabled={!online}
          // A phone would open its keyboard over the lists.
          autoFocus={!openList}
          attach
          // With no provider nothing could answer: the text stays here and
          // the way to one is offered instead.
          start={(text, files) => {
            if (provider.value?.configured !== false)
              return start(text, model, files);
            document
              .querySelector<HTMLElement>(`#${freeStartId} button`)
              ?.focus();
            return false;
          }}
        >
          {(text) => (
            <>
              <Button
                class="start-place"
                title="It starts in Scratch, and µAgent suggests where it belongs once it knows. Choose another place here."
                disabled={!online}
                onClick={() => newPlace("conversation", text)}
              >
                <LayoutGrid />
                <span class="truncate">Scratch</span>
                <ChevronDown />
              </Button>
              <SheetButton
                label="Model for this conversation"
                title="Model and effort"
                className="model-control"
                buttonClass="model-selector"
                disabled={!online}
                trigger={
                  <>
                    <Gauge />
                    <span class="truncate">
                      {model?.label || "Default model"}
                    </span>
                    <ChevronDown />
                  </>
                }
              >
                {(close) => (
                  <ModelPicker
                    session={{ id: "new-conversation", generation: "" }}
                    selection={model?.label}
                    save={(label, picked, effort) =>
                      setModel({ label, model: picked, effort })
                    }
                    close={close}
                    online={online}
                    running={false}
                  />
                )}
              </SheetButton>
            </>
          )}
        </StartField>
      </div>
      <HomeLists
        sessions={catalogue.sessions}
        spaces={catalogue.spaces || NO_SPACES}
        choose={choose}
        all={openList}
      />
      <dl class="tips">
        {(
          [
            [
              "Folders",
              "A folder’s name in the list opens its overview: what works, what needs you, spend and changes.",
            ],
            [
              <kbd>{keysOf("search").join(" ")}</kbd>,
              "Searches every conversation, command and setting.",
            ],
            [<kbd>?</kbd>, "Lists the keyboard shortcuts."],
          ] as const
        ).map(([lead, text], index) => (
          <div key={index}>
            <dt>{lead}</dt>
            <dd>{text}</dd>
          </div>
        ))}
      </dl>
    </div>
  );
}
