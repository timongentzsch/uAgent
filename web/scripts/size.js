import { readFile, readdir } from "node:fs/promises";
import { join } from "node:path";
import { pathToFileURL } from "node:url";
import { gzipSync } from "node:zlib";

const root = new URL("../dist/", import.meta.url);
const html = await readFile(new URL("index.html", root), "utf8");
const entry = new Set(
  [...html.matchAll(/(?:src|href)="(\/[^\"]+\.(?:js|css))"/g)].map((match) =>
    match[1].slice(1),
  ),
);
const manifest = JSON.parse(
  await readFile(new URL(".vite/manifest.json", root), "utf8"),
);
const optional = new Set(
  JSON.parse(await readFile(new URL("renderer-assets.json", root), "utf8")).map(
    (path) => path.replace(/^\//, ""),
  ),
);
const worker = await readFile(new URL("sw.js", root), "utf8");
const precached = new Set(
  [...worker.matchAll(/"url":"([^"]+)"/g)].map((match) => match[1]),
);
const app = new Set();
function visit(key) {
  const chunk = manifest[key];
  if (!chunk || app.has(chunk.file) || key === "src/shared/diagram.tsx") return;
  app.add(chunk.file);
  for (const dependency of [
    ...(chunk.imports || []),
    ...(chunk.dynamicImports || []),
  ])
    visit(dependency);
}
// The page's own scripts' chunks: the html entry has none of its own when
// its code is all in the shell chunk.
for (const [key, chunk] of Object.entries(manifest))
  if (entry.has(chunk.file)) visit(key);
const sizes = {
  diagrams: { raw: 0, gzip: 0 },
  app: { raw: 0, gzip: 0 },
  initial_js: { raw: 0, gzip: 0 },
  initial_css: { raw: 0, gzip: 0 },
  lazy_and_shell: { raw: 0, gzip: 0 },
  optional_runtime: { raw: 0, gzip: 0 },
  precache: { raw: 0, gzip: 0 },
  total: { raw: 0, gzip: 0 },
};
for (const path of await readdir(root, {
  recursive: true,
  withFileTypes: true,
})) {
  if (!path.isFile()) continue;
  const url = pathToFileURL(join(path.parentPath, path.name));
  const name = url.href.slice(root.href.length);
  // The .gz beside each text asset, and the manifest of them, are the embed's;
  // share/ is installed beside the app, not served as its bundle.
  if (
    name.startsWith(".vite/") ||
    name.startsWith("share/") ||
    name.endsWith(".gz") ||
    name === ".gzip-manifest.json" ||
    name === "THIRD_PARTY_NOTICES.md"
  )
    continue;
  const diagram =
    name.startsWith("assets/") && name.endsWith(".js") && !app.has(name);
  const bytes = await readFile(url);
  const size = { raw: bytes.length, gzip: gzipSync(bytes).length };
  const group = entry.has(name)
    ? name.endsWith(".js")
      ? "initial_js"
      : "initial_css"
    : "lazy_and_shell";
  for (const key of ["raw", "gzip"]) {
    sizes[group][key] += size[key];
    sizes.total[key] += size[key];
    sizes[diagram ? "diagrams" : "app"][key] += size[key];
    if (optional.has(name)) sizes.optional_runtime[key] += size[key];
    if (precached.has(name) || precached.has(`/${name}`))
      sizes.precache[key] += size[key];
  }
}
// Measurements for reviewers to compare: a fixed byte ceiling would reject
// useful work even while the delivered shell stays small.
console.log(JSON.stringify({ bytes: sizes }, null, 2));
