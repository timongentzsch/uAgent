import { defineConfig } from "vite";
import { VitePWA } from "vite-plugin-pwa";
import { fileURLToPath } from "node:url";
import { withBreakpoints } from "./src/shared/breakpoints.ts";
import { readFileSync } from "node:fs";
import { themeScript } from "./src/boot/theme.ts";
const optionalAssets = new Set();
const outDir = process.env.UAGENT_WEB_OUT_DIR || "dist";
const tokens = () =>
  readFileSync(
    new URL("./src/shared/styles/tokens.css", import.meta.url),
    "utf8",
  );
const rendererManifest = () => ({
  name: "renderer-assets",
  generateBundle(_options, bundle) {
    const chunks = Object.values(bundle).filter(
      (item) => item.type === "chunk",
    );
    const byFile = new Map(chunks.map((chunk) => [chunk.fileName, chunk]));
    const roots = new Set(
      chunks
        .filter((chunk) =>
          [...chunk.moduleIds].some((id) =>
            /\/(?:diagram\.tsx|math\.ts|highlight\.ts|browser\.tsx|terminal\.tsx)$/.test(
              id,
            ),
          ),
        )
        .map((chunk) => chunk.fileName),
    );
    // Every file reached from `from` through chunk imports, with the assets
    // and styles those chunks bring; a chunk `stop` names is not entered.
    const reach = (from, stop = () => false) => {
      const seen = new Set();
      const pending = [...from];
      while (pending.length) {
        const file = pending.pop();
        if (seen.has(file) || stop(file)) continue;
        seen.add(file);
        const chunk = byFile.get(file);
        pending.push(
          ...(chunk?.imports || []),
          ...(chunk?.dynamicImports || []),
        );
        for (const asset of [
          ...(chunk?.viteMetadata?.importedAssets || []),
          ...(chunk?.viteMetadata?.importedCss || []),
        ])
          seen.add(asset);
      }
      return seen;
    };
    for (const file of reach(roots)) optionalAssets.add(file);
    // What the entries reach without entering a renderer stays core, shared
    // shell and conversation dependencies included.
    const core = reach(
      chunks.filter((chunk) => chunk.isEntry).map((chunk) => chunk.fileName),
      (file) => roots.has(file) && !byFile.get(file)?.isEntry,
    );
    for (const file of core) optionalAssets.delete(file);
    this.emitFile({
      type: "asset",
      fileName: "renderer-assets.json",
      source: JSON.stringify([...optionalAssets].map((path) => `/${path}`)),
    });
  },
});
export default defineConfig({
  esbuild: { jsx: "automatic", jsxImportSource: "preact" },
  plugins: [
    rendererManifest(),
    {
      // /theme.js, written out with the keys, zoom range, panes and
      // backgrounds the app keeps (src/boot/theme.ts).
      name: "theme-script",
      configureServer(server) {
        server.middlewares.use("/theme.js", (_request, response) => {
          response.setHeader("Content-Type", "text/javascript");
          response.end(themeScript(tokens()));
        });
      },
      generateBundle() {
        this.emitFile({
          type: "asset",
          fileName: "theme.js",
          source: themeScript(tokens()),
        });
      },
    },
    {
      // Each `(--name)` a stylesheet writes in a query becomes its query.
      name: "breakpoints",
      enforce: "pre",
      transform(code, id) {
        if (/\.css(\?|$)/.test(id) && id.includes("/src/"))
          return withBreakpoints(code);
      },
    },
    {
      // elkjs is large and only an alternative layout: Mermaid lays an
      // unregistered algorithm out with dagre, so no diagram type is lost.
      name: "mermaid-without-elk",
      enforce: "pre",
      transform(code, id) {
        if (!code.includes("elkLayoutLoaders()")) return;
        if (!id.includes("/node_modules/mermaid/")) return;
        return code.replace("...elkLayoutLoaders()", "");
      },
    },
    {
      name: "modern-math-fonts",
      enforce: "pre",
      transform(code, id) {
        if (!id.endsWith("/katex.min.css")) return;
        // Every supported browser reads WOFF2: the TTF and WOFF copies go.
        return code.replace(
          /src:([^;}]+)([;}])/g,
          (declaration, sources, end) => {
            const woff2 = sources
              .split(",")
              .find((source) => source.includes(".woff2"));
            return woff2 ? `src:${woff2}${end}` : declaration;
          },
        );
      },
    },
    VitePWA({
      strategies: "injectManifest",
      srcDir: "src",
      filename: "sw.ts",
      injectRegister: false,
      registerType: "prompt",
      manifest: {
        id: "/",
        name: "µAgent",
        short_name: "µAgent",
        start_url: "/",
        scope: "/",
        display: "standalone",
        background_color: "#000000",
        theme_color: "#000000",
        icons: [
          { src: "/icon-192.png", sizes: "192x192", type: "image/png" },
          { src: "/icon-512.png", sizes: "512x512", type: "image/png" },
          {
            src: "/icon-maskable.png",
            sizes: "512x512",
            type: "image/png",
            purpose: "maskable",
          },
        ],
      },
      injectManifest: {
        rollupFormat: "iife",
        globPatterns: ["**/*.{html,json,js,css,woff2,png,webmanifest}"],
        // Preview pages load these directly from their host.
        globIgnores: ["**/design-helper.js", "**/deck-print.js"],
        maximumFileSizeToCacheInBytes: 2 * 1024 * 1024,
        manifestTransforms: [
          async (entries) => ({
            manifest: entries.filter(
              (entry) => !optionalAssets.has(entry.url.replace(/^\//, "")),
            ),
          }),
        ],
      },
    }),
  ],
  build: {
    outDir,
    manifest: true,
    // Mermaid's lazy renderer is the largest chunk; the warning is for
    // eager ones.
    chunkSizeWarningLimit: 700,
    target: "es2022",
    cssCodeSplit: true,
    assetsInlineLimit: 0,
    rollupOptions: {
      input: {
        index: fileURLToPath(new URL("index.html", import.meta.url)),
      },
      // What the page loads first is one script and one stylesheet, not a
      // chunk for each module the lazy panes share with it.
      output: {
        codeSplitting: { groups: [{ name: "index", tags: ["$initial"] }] },
      },
    },
  },
});
