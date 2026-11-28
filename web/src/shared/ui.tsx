// Base styles load with the primitives every surface is built from, so they
// always precede feature styles, however the bundle is split.
import "./styles/tokens.css";
import "./styles/base.css";
import "./styles/primitives.css";
import "./styles/a11y.css";
import "./focus.ts";
import { copiedFeedbackMs } from "./limits.ts";
import {
  Component,
  createContext,
  h,
  type ComponentChildren,
  type ComponentType,
  type FunctionComponent,
  type ButtonHTMLAttributes,
  type HTMLAttributes,
  type Ref,
  type RefObject,
  type SelectHTMLAttributes,
} from "preact";
import { failure, type State } from "./types.ts";
import {
  useContext,
  useEffect,
  useId,
  useLayoutEffect,
  useRef,
  useState,
} from "preact/hooks";
import {
  ChevronRight,
  X,
  Check,
  Copy,
  CircleAlert,
  TriangleAlert,
  Info,
} from "lucide-preact";
import { markPath } from "./mark.ts";
import { animateOut, motionMs } from "./motion.ts";
import { useDismiss } from "./dismiss.ts";
import { usePhone } from "./layout.ts";
import { useSheetSwipe } from "./swipe.ts";
import { DataText } from "./placeholder.tsx";
export { Placeholder, DataText, usePlaceholder } from "./placeholder.tsx";

export { Input, Textarea, Select } from "./form-controls.tsx";
import { Input, Select } from "./form-controls.tsx";

import { cleanText } from "./display.ts";
import { useResource } from "./use-resource.ts";
export { cleanText };
import { formatFullMoment, formatMoment, useNow } from "./time.ts";
import { devicePrefs } from "./device-prefs.ts";
import { useStored } from "./storage.ts";

const propsChanged = (prior: object, next: object) =>
  Object.entries(next).some(
    ([key, value]) => (prior as Record<string, unknown>)[key] !== value,
  );

// `View`, rendered only when a prop changes identity; of a session's
// `state`, only when one of the `fields` it reads does, or with none named
// any field but the transcript's view, which every streamed node replaces.
export function updateChecked<P extends object>(
  View: FunctionComponent<P>,
  fields?: (keyof State)[],
) {
  return class extends Component<P> {
    shouldComponentUpdate(next: P) {
      const { state: before, ...prior } = this.props as { state?: State };
      const { state: after, ...rest } = next as { state?: State };
      if (propsChanged(prior, rest) || !before !== !after) return true;
      const keys = fields || [
        ...(Object.keys({ ...before, ...after }) as (keyof State)[]),
      ];
      return keys.some(
        (key) => key !== "view" && before?.[key] !== after?.[key],
      );
    }
    render(props: P) {
      return <View {...props} />;
    }
  };
}

// `value` is an ISO string or epoch ms.
export function Time({
  value,
  brief,
}: {
  value?: string | number;
  brief?: boolean;
}) {
  const [prefs] = useStored(devicePrefs.time);
  const now = useNow(prefs.style !== "absolute");
  if (value == null || value === "") return null;
  const date = new Date(value);
  if (Number.isNaN(date.getTime())) return null;
  return (
    <time dateTime={date.toISOString()} title={formatFullMoment(date, prefs)}>
      <DataText>{formatMoment(date, prefs, now, undefined, brief)}</DataText>
    </time>
  );
}
export async function copyText(text: string) {
  if (navigator.clipboard) return navigator.clipboard.writeText(text);
  // The Clipboard API needs HTTPS; over HTTP a user-initiated copy still works.
  const field = document.createElement("textarea");
  field.value = text;
  field.readOnly = true;
  field.style.cssText = "position:fixed;left:-9999px";
  const focused = document.activeElement;
  (
    (focused instanceof Element ? focused.closest("dialog[open]") : null) ||
    document.body
  ).append(field);
  field.select();
  try {
    if (!document.execCommand("copy"))
      throw new Error("Copy is unavailable in this browser");
  } finally {
    field.remove();
    if (focused instanceof HTMLElement) focused.focus();
  }
}
export function CodeCopy({ text }: { text: string }) {
  const [status, setStatus] = useState("");
  const swapped = useRef(false);
  if (status) swapped.current = true;
  useEffect(() => {
    if (!status) return;
    const timer = setTimeout(() => setStatus(""), copiedFeedbackMs);
    return () => clearTimeout(timer);
  }, [status]);
  return (
    <>
      <IconButton
        variant="secondary"
        class="swap-feedback"
        data-swapped={swapped.current || undefined}
        label={status || "Copy code"}
        onClick={async () => {
          try {
            await copyText(text);
            setStatus("Copied!");
          } catch (error) {
            setStatus(failure(error).message);
          }
        }}
      >
        {status === "Copied!" ? <Check /> : <Copy />}
      </IconButton>
      <span class="sr-only" role="status">
        {status}
      </span>
    </>
  );
}
export function Mark({ className = "" }: { className?: string }) {
  return (
    <svg
      class={`mark ${className}`}
      viewBox="0 0 16 16"
      role="img"
      aria-label="uAgent"
    >
      <path fill="currentColor" d={markPath} />
    </svg>
  );
}
export function Field({
  label,
  children,
  help,
}: {
  label: string;
  children: ComponentChildren;
  help?: string;
}) {
  return (
    <label class="field">
      <span class="field-label">{label}</span>
      {children}
      {help && <small class="muted">{help}</small>}
    </label>
  );
}
export function Switch({
  label,
  checked,
  onChange,
  disabled,
}: {
  label: string;
  checked: boolean;
  onChange: (checked: boolean) => void;
  disabled?: boolean;
}) {
  return (
    <span class="switch">
      <Input
        type="checkbox"
        role="switch"
        switch
        aria-label={label}
        checked={checked}
        disabled={disabled}
        onChange={(event) => onChange(event.currentTarget.checked)}
      />
    </span>
  );
}

// A choice shown as a row's trailing value; still a native select, so a
// phone opens its own picker.
export function ValueSelect(props: SelectHTMLAttributes<HTMLSelectElement>) {
  return <Select {...props} class="value-select" />;
}

export function SectionTitle({ children }: { children: ComponentChildren }) {
  return (
    <h3 class="section-title caption">
      <DataText>{children}</DataText>
    </h3>
  );
}

// `action` acts on the whole group (Add) and ends its caption.
export function Group({
  title,
  action,
  footer,
  children,
}: {
  title?: string;
  action?: ComponentChildren;
  footer?: ComponentChildren;
  children: ComponentChildren;
}) {
  return (
    <section class="group" aria-label={title}>
      {action ? (
        <div class="group-caption">
          <SectionTitle>{title}</SectionTitle>
          {action}
        </div>
      ) : (
        title && <SectionTitle>{title}</SectionTitle>
      )}
      <div class="group-rows divided">{children}</div>
      {footer && <p class="group-footer small">{footer}</p>}
    </section>
  );
}

// With `onClick` the whole row is the button and shows a chevron.
export function Row({
  icon,
  label,
  detail,
  children,
  onClick,
  destructive = false,
  current,
  disabled,
  expanded,
  flush = false,
}: {
  icon?: ComponentChildren;
  label: ComponentChildren;
  detail?: ComponentChildren;
  children?: ComponentChildren;
  onClick?: ButtonHTMLAttributes<HTMLButtonElement>["onClick"];
  disabled?: boolean;
  destructive?: boolean;
  current?: boolean;
  // A disclosure: detail opens in place below the row.
  expanded?: boolean;
  // Level with the fields of a form instead of inset in a list.
  flush?: boolean;
}) {
  const body = (
    <>
      {icon && <span class="row-icon">{icon}</span>}
      <span class="row-text">
        <span class="row-label">
          <DataText>{label}</DataText>
        </span>
        {detail && (
          <small class="row-detail">
            <DataText>{detail}</DataText>
          </small>
        )}
      </span>
      {children && <span class="row-value">{children}</span>}
    </>
  );
  return onClick ? (
    <Button
      variant="quiet"
      class={`row entry${destructive ? " destructive-row" : ""}`}
      aria-current={current ? "page" : undefined}
      aria-expanded={expanded}
      disabled={disabled}
      onClick={onClick}
    >
      {body}
      <ChevronRight class="row-chevron" />
    </Button>
  ) : (
    <div class={flush ? "row flush-row" : "row"}>{body}</div>
  );
}

export function Welcome({
  title,
  tips,
  children,
}: {
  title: string;
  // Each a short lead (a key, a word) and what it does.
  tips: [ComponentChildren, ComponentChildren][];
  children?: ComponentChildren;
}) {
  return (
    <div class="empty">
      <Mark className="cursor-mark" />
      <h2>{title}</h2>
      {children}
      <dl class="tips">
        {tips.map(([lead, text], index) => (
          <div key={index}>
            <dt>{lead}</dt>
            <dd>{text}</dd>
          </div>
        ))}
      </dl>
    </div>
  );
}

export function EmptyState({
  children,
  action,
}: {
  children: ComponentChildren;
  action?: ComponentChildren;
}) {
  return (
    <div class="empty-state" role="status">
      <p>{children}</p>
      {action}
    </div>
  );
}

export function ConfirmModal({
  title,
  children,
  action = title,
  busy,
  error,
  confirm,
  close,
}: {
  title: string;
  children: ComponentChildren;
  action?: string;
  busy?: boolean;
  error?: unknown;
  confirm: () => void;
  close: () => void;
}) {
  return (
    <Modal title={title} close={close}>
      <p>{children}</p>
      {error != null && <LoadError error={error} />}
      <Actions>
        <Button onClick={close}>Cancel</Button>
        <Button variant="destructive" busy={busy} onClick={confirm}>
          {action}
        </Button>
      </Actions>
    </Modal>
  );
}

// A row of a title and controls along an edge of its pane: one height and
// one inset on every side, wherever it is.
export function Bar({
  as = "div",
  density,
  edge,
  title,
  class: className = "",
  children,
  ...props
}: Omit<HTMLAttributes<HTMLElement>, "title"> & {
  as?: "div" | "header" | "footer";
  density?: "flush";
  edge?: "top" | "bottom";
  title?: ComponentChildren;
}) {
  return h(
    as,
    {
      ...props,
      class: `bar ${className}`.trim(),
      "data-density": density,
      "data-edge": edge,
    },
    title != null && <strong class="bar-title truncate">{title}</strong>,
    children,
  );
}
// A row of controls that wraps when it runs out of room.
export function Cluster({
  align = "start",
  narrow,
  class: className = "",
  children,
  ...props
}: HTMLAttributes<HTMLDivElement> & {
  align?: "start" | "end" | "between";
  // What the row does in a narrow column: by default it wraps.
  narrow?: "stack";
}) {
  return (
    <div
      {...props}
      class={`cluster ${className}`.trim()}
      data-align={align === "start" ? undefined : align}
      data-narrow={narrow}
    >
      {children}
    </div>
  );
}
export function Actions({ children }: { children: ComponentChildren }) {
  return (
    <Cluster align="end" class="dialog-actions">
      {children}
    </Cluster>
  );
}
// A field and the controls beside it. They share the row only while both
// fit: the controls take the next row before the field is squeezed.
export function InputRow({
  as = "div",
  class: className = "",
  children,
  rowRef,
  ...props
}: HTMLAttributes<HTMLElement> & {
  as?: "div" | "form";
  rowRef?: Ref<HTMLElement>;
}) {
  return h(
    as,
    { ...props, ref: rowRef, class: `input-row ${className}`.trim() },
    children,
  );
}
// A loading indicator that lives for a single frame IS the flash: it shows
// once SHOW_AFTER_MS has passed, so fast resolves draw nothing.
const SHOW_AFTER_MS = 150;
function useDelayed() {
  const [visible, setVisible] = useState(false);
  useEffect(() => {
    const timer = setTimeout(() => setVisible(true), SHOW_AFTER_MS);
    return () => clearTimeout(timer);
  }, []);
  return visible;
}

// A view whose shape is known draws itself from sample data (see
// <Placeholder>); text of unknown length draws these lines; a <Spinner> is
// for an action's progress, or a surface whose shape cannot be known.
export function Skeleton({
  rows = 3,
  label = "Loading…",
}: {
  rows?: number;
  label?: string;
}) {
  if (!useDelayed()) return null;
  return (
    <div class="skeleton" role="status" aria-label={label} aria-busy="true">
      <small class="loading-label">{label}</small>
      <div aria-hidden="true">
        {Array.from({ length: rows }, (_, index) => (
          <span key={index} />
        ))}
      </div>
    </div>
  );
}

export function Spinner({
  label = "Loading…",
  surface = false,
}: {
  label?: string;
  surface?: boolean;
}) {
  if (!useDelayed()) return null;
  return (
    <div
      class={`loading-indicator small${surface ? " loading-surface" : ""}`}
      role="status"
      aria-label={label}
      aria-busy="true"
      aria-live="polite"
    >
      <span class="spinner" aria-hidden="true" />
      <span>{label}</span>
    </div>
  );
}
const toneIcons = { error: CircleAlert, warning: TriangleAlert, info: Info };

// Every message to the person. Only its text is the live region, so an
// action beside it is not read out with it.
export function Notice({
  tone,
  children,
  action,
  id,
}: {
  tone: keyof typeof toneIcons;
  children: ComponentChildren;
  action?: ComponentChildren;
  id?: string;
}) {
  const Icon = toneIcons[tone];
  return (
    <span class="notice" data-tone={tone}>
      <Icon />
      <span id={id} role={tone === "error" ? "alert" : "status"}>
        {children}
      </span>
      {action}
    </span>
  );
}
export function LoadError({
  error,
  retry,
}: {
  error: unknown;
  retry?: () => void;
}) {
  return (
    <Notice
      tone="error"
      action={retry && <Button onClick={retry}>Retry</Button>}
    >
      {failure(error).message}
    </Notice>
  );
}
// Contains a render failure to its subtree: one malformed event or message
// must not blank the whole interface.
export class ErrorBoundary extends Component<
  { children: ComponentChildren },
  { error?: unknown }
> {
  componentDidCatch(error: unknown) {
    this.setState({ error });
  }
  render() {
    return this.state.error !== undefined ? (
      <LoadError
        error={this.state.error}
        retry={() => this.setState({ error: undefined })}
      />
    ) : (
      this.props.children
    );
  }
}
export function Button({
  variant = "secondary",
  size = "default",
  busy = false,
  class: className = "",
  buttonRef,
  children,
  disabled,
  ...props
}: ButtonHTMLAttributes<HTMLButtonElement> & {
  variant?: "primary" | "secondary" | "quiet" | "destructive";
  size?: "default" | "compact" | "icon";
  busy?: boolean;
  buttonRef?: Ref<HTMLButtonElement>;
}) {
  return (
    <button
      type="button"
      {...props}
      ref={buttonRef}
      class={`${variant} ${size === "default" ? "" : `${size}-button`} ${className}`}
      disabled={disabled || busy}
      aria-busy={busy || undefined}
    >
      {busy && <span class="spinner" aria-hidden="true" />}
      {children}
    </button>
  );
}

export function IconButton({
  label,
  children,
  ...props
}: ButtonHTMLAttributes<HTMLButtonElement> & {
  label: string;
  variant?: "primary" | "secondary" | "quiet";
  buttonRef?: Ref<HTMLButtonElement>;
}) {
  return (
    <Button
      variant="quiet"
      size="icon"
      aria-label={label}
      title={label}
      {...props}
    >
      {children}
    </Button>
  );
}

// For content that draws its own header (a settings sheet with Back).
const DialogContext = createContext<{
  title: string;
  titleId: string;
  heading: RefObject<HTMLHeadingElement | null>;
  close: () => void;
} | null>(null);

// The close of the dialog around the caller: plays its exit, as Close does.
export const useDialogClose = () => useContext(DialogContext)!.close;
export const useDialog = () => useContext(DialogContext);

// Modal renders it unless its content renders its own.
export function DialogHeader({
  title,
  leading,
  actions,
}: {
  title: string;
  leading?: ComponentChildren;
  actions?: ComponentChildren;
}) {
  const dialog = useContext(DialogContext)!;
  return (
    <header>
      {leading}
      <h2 id={dialog.titleId} ref={dialog.heading} tabIndex={-1}>
        {title}
      </h2>
      {actions && <span class="dialog-header-actions">{actions}</span>}
      <IconButton
        label={`Close ${dialog.title.toLowerCase()}`}
        onClick={dialog.close}
      >
        <X />
      </IconButton>
    </header>
  );
}

export function Modal({
  title,
  children,
  close,
  className = "",
  size = "m",
  layout = "content",
  actions,
  header = true,
  swipeable = true,
  edge = true,
  backAddress,
  hidden = false,
}: {
  title: string;
  children: ComponentChildren;
  close: () => void;
  // Closed with its content kept: what runs in it runs on.
  hidden?: boolean;
  className?: string;
  // One of the --dialog-* widths. "s" is a sheet of a few actions, which
  // rises from the bottom on a phone instead of filling the screen.
  size?: "s" | "m" | "l" | "xl";
  // "sheet": full height at the right edge (full screen on a phone).
  // "spotlight": centered high in the window, as tall as its content.
  layout?: "content" | "panel" | "sheet" | "spotlight";
  actions?: ComponentChildren;
  // False when the content renders its own DialogHeader and .dialog-body.
  header?: boolean;
  // False for a sheet whose content takes the touches itself (terminal,
  // browser); otherwise a sheet on a phone is pulled down to close.
  swipeable?: boolean;
  // False for the drawer, which came in from the edge a swipe starts at.
  edge?: boolean;
  backAddress?: string;
}) {
  const ref = useRef<HTMLDialogElement>(null);
  const phone = usePhone();
  // A tap on the scrim closes. The scrim targets the dialog element, as does
  // its own padding, so the point decides; a press that began inside (a text
  // selection dragged out) does not count.
  const pressedScrim = useRef(false);
  const onScrim = (event: MouseEvent) => {
    const dialog = ref.current;
    if (!dialog || event.target !== dialog) return false;
    const box = dialog.getBoundingClientRect();
    return (
      event.clientX < box.left ||
      event.clientX > box.right ||
      event.clientY < box.top ||
      event.clientY > box.bottom
    );
  };
  const heading = useRef<HTMLHeadingElement>(null);
  const titleId = useId();
  // Every way the person closes it (Close, Escape, the back gesture) plays
  // the exit first; a parent that unmounts it (a swap) is instant.
  const leaving = useRef(false);
  const mounted = useRef(true);
  const requestClose = () => {
    if (leaving.current) return;
    if (!motionMs("base")) return close();
    leaving.current = true;
    // A parent that replaced this dialog meanwhile owns its state now.
    void animateOut(ref.current).then(() => mounted.current && close());
  };
  useDismiss(!hidden, requestClose, edge, backAddress);
  useSheetSwipe(ref, requestClose, layout === "sheet" && swipeable && phone);
  useLayoutEffect(() => {
    const dialog = ref.current;
    if (hidden || !dialog) return;
    const prior = document.activeElement;
    // Shown again, it is as it was before its exit played.
    mounted.current = true;
    leaving.current = false;
    dialog.inert = false;
    dialog.removeAttribute("data-leaving");
    dialog.showModal();
    // Start at the dialog's title instead of highlighting its first action.
    // Tab still reaches Close; native modality and focus restoration remain.
    heading.current?.focus({ preventScroll: true });
    return () => {
      mounted.current = false;
      dialog.close();
      const target =
        prior instanceof HTMLElement && prior.isConnected
          ? prior
          : document.activeElement;
      const restored =
        target instanceof HTMLDialogElement
          ? target.querySelector<HTMLElement>("header > h2")
          : target;
      if (restored instanceof HTMLElement)
        restored.focus({ preventScroll: true });
    };
  }, [hidden]);
  return (
    <dialog
      ref={ref}
      class={className}
      data-size={size}
      data-layout={layout}
      // A content-drawn header's title follows its navigation; the dialog
      // keeps its own name.
      aria-labelledby={header ? titleId : undefined}
      aria-label={header ? undefined : title}
      onCancel={(event) => {
        event.preventDefault();
        requestClose();
      }}
      onPointerDown={(event) => {
        pressedScrim.current = onScrim(event);
      }}
      onClick={(event) => {
        if (pressedScrim.current && onScrim(event)) requestClose();
      }}
    >
      <DialogContext.Provider
        value={{
          title,
          titleId,
          heading,
          close: requestClose,
        }}
      >
        {header ? (
          <>
            <DialogHeader title={title} actions={actions} />
            <div class="dialog-body">{children}</div>
          </>
        ) : (
          children
        )}
      </DialogContext.Provider>
    </dialog>
  );
}

const modules = new WeakMap<object, unknown>();

async function preloadDeferred<P extends object>(
  load: () => Promise<{ default: ComponentType<P> }>,
) {
  const cached = modules.get(load) as ComponentType<P> | undefined;
  if (cached) return cached;
  const module = await load();
  modules.set(load, module.default);
  return module.default;
}

// Loaded ahead of their use: once loaded, a Deferred draws at once, its
// focus and layout in its first frame.
export function warmDeferred(
  ...loads: (() => Promise<{ default: ComponentType<never> }>)[]
) {
  for (const load of loads) preloadDeferred(load).catch(() => {});
}

// The caller owns the surface and its placeholder.
export function Deferred<P extends object>({
  load,
  fallback,
  ownsDialog = false,
  ...props
}: P & {
  load: () => Promise<{ default: ComponentType<P> }>;
  fallback: ComponentChildren;
  // The whole content of a Modal with header={false}.
  ownsDialog?: boolean;
}) {
  const dialog = useContext(DialogContext);
  const {
    value: Component,
    error,
    retry,
  } = useResource(
    () => preloadDeferred(load),
    [load],
    () => modules.get(load) as ComponentType<P> | undefined,
  );
  if (Component) return <Component {...(props as P)} />;
  const shown = error ? <LoadError error={error} retry={retry} /> : fallback;
  // The content of a headerless dialog: loading or failed, it still shows
  // the dialog's title and Close.
  return ownsDialog && dialog ? (
    <>
      <DialogHeader title={dialog.title} />
      <div class="dialog-body">{shown}</div>
    </>
  ) : (
    shown
  );
}
