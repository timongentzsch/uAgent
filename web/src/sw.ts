// The service worker: precaches the app shell, keeps the renderer files
// across updates and shows notifications. It never caches API traffic.

declare const self: ServiceWorkerGlobalScope & {
  __WB_MANIFEST: import("workbox-precaching").PrecacheEntry[];
};
interface Attention {
  id?: string;
  session_id?: string;
  // Present when the host's notification detail is on.
  title?: string;
  reason?: string;
}
const reasons: Record<string, string> = {
  approval: "Needs your approval",
  question: "Has a question for you",
  error: "Ran into an error",
  finished: "Finished",
};
import {
  precacheAndRoute,
  createHandlerBoundToURL,
  matchPrecache,
} from "workbox-precaching";
import { registerRoute, NavigationRoute } from "workbox-routing";
import { dropOldest, maxAttentionReceipts } from "./shared/limits.ts";
// Exact build-manifest URLs only. API, SSE, uploads, credentials and drafts
// never enter a cache; mutations never enter an offline queue.
precacheAndRoute(self.__WB_MANIFEST);
registerRoute(
  new NavigationRoute(createHandlerBoundToURL("/index.html"), {
    allowlist: [/^\/$/],
  }),
);
// One cache across builds: a renderer file keeps its name while its content
// does, so an update fetches only what changed.
const RENDERERS = "uagent-renderers";
let rendererConfig: Promise<Set<string>> | undefined;
function renderers() {
  return (rendererConfig ??= matchPrecache("/renderer-assets.json")
    .then((response) => response?.json())
    .then(
      (paths: unknown) =>
        new Set(
          Array.isArray(paths)
            ? paths.filter((path): path is string => typeof path === "string")
            : [],
        ),
    )
    .catch(() => {
      // A failed read is retried next time, never remembered as the list.
      rendererConfig = undefined;
      return new Set<string>();
    }));
}
async function cacheRenderers(paths: unknown) {
  const assets = await renderers();
  const cache = await caches.open(RENDERERS);
  if (!Array.isArray(paths)) return;
  await Promise.all(
    paths.map(async (path) => {
      if (typeof path !== "string") return;
      const url = new URL(path, self.location.origin);
      if (url.origin !== self.location.origin || !assets.has(url.pathname))
        return;
      const request = new Request(url.href, { credentials: "same-origin" });
      if (await cache.match(request)) return;
      const response = await fetch(request);
      if (response.ok) await cache.put(request, response);
    }),
  );
}
registerRoute(
  ({ url, request }) =>
    request.method === "GET" &&
    url.origin === self.location.origin &&
    url.pathname.startsWith("/assets/"),
  async ({ url, request }) => {
    if (!(await renderers()).has(url.pathname)) return fetch(request);
    const cache = await caches.open(RENDERERS);
    const cached = await cache.match(request);
    if (cached) return cached;
    const response = await fetch(request);
    if (response.ok) await cache.put(request, response.clone());
    return response;
  },
);
self.addEventListener("activate", (event) => {
  event.waitUntil(
    renderers().then(async (assets) => {
      // Without the current list nothing can be told stale.
      if (!assets.size) return;
      const cache = await caches.open(RENDERERS);
      for (const request of await cache.keys())
        if (!assets.has(new URL(request.url).pathname))
          await cache.delete(request);
    }),
  );
});
const shown = new Set<string>();
// A payload it cannot trust still shows the generic notification: WebKit
// revokes a subscription whose pushes show nothing.
async function attention(payload: Attention | undefined) {
  const data =
    /^[a-f0-9:.-]{1,150}$/.test(payload?.id || "") &&
    /^[a-f0-9]{16,64}$/.test(payload?.session_id || "")
      ? payload
      : undefined;
  await self.registration.showNotification(
    data?.title || "µAgent needs your attention",
    {
      body: data?.title
        ? (reasons[data.reason || ""] ?? "Needs your attention")
        : "Open the app to see what the conversation needs.",
      tag: data?.id ?? "attention",
      icon: "/icon-192.png",
      badge: "/icon-192.png",
      data: data && { session_id: data.session_id, decision: data.id },
    },
  );
}
self.addEventListener("message", (event) => {
  if (event.data?.type === "ACTIVATE_UPDATE") self.skipWaiting();
  if (event.data?.type === "CACHE_RENDERERS")
    event.waitUntil(cacheRenderers(event.data.paths));
  if (event.data?.type === "ATTENTION" && !shown.has(event.data.id)) {
    shown.add(event.data.id);
    dropOldest(shown, maxAttentionReceipts);
    event.waitUntil(attention(event.data));
  }
});
self.addEventListener("push", (event) => {
  // Every delivered push attempts a user-visible notification. No silent push,
  // sensitive fetch, or approval/execution from a background event.
  let data;
  try {
    data = event.data?.json();
  } catch {}
  event.waitUntil(attention(data));
});
self.addEventListener("notificationclick", (event) => {
  event.notification.close();
  const id = event.notification.data?.session_id;
  // To the decision itself: the app opens the session and focuses it.
  const decision = encodeURIComponent(event.notification.data?.decision || "");
  const target = new URL(
    /^[a-f0-9]{16,64}$/.test(id || "")
      ? `/#session=${id}&decision=${decision}`
      : "/",
    self.location.origin,
  ).href;
  event.waitUntil(
    (async () => {
      const windows = await self.clients.matchAll({
        type: "window",
        includeUncontrolled: true,
      });
      const existing = windows.find(
        (window) => new URL(window.url).origin === self.location.origin,
      );
      if (existing) {
        existing.postMessage({ type: "OPEN_SESSION", id, decision });
        await existing.focus();
      } else await self.clients.openWindow(target);
    })(),
  );
});
