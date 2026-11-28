import { cp, readdir, readFile, rename, rm, writeFile } from "node:fs/promises";
import { extname, relative, resolve } from "node:path";
import { createHash } from "node:crypto";
import { gzipSync } from "node:zlib";
import { buildState } from "./build-state.js";

const root = resolve(import.meta.dirname, "..");
const current = resolve(root, "dist");
const next = resolve(root, "dist.next");
const previous = resolve(root, "dist.previous");
const inputs = JSON.parse(
  await readFile(resolve(root, "node_modules/.uagent-build-inputs.json")),
);
if (inputs.source !== (await buildState(root)).source)
  throw new Error("Frontend inputs changed during the build; run it again.");

async function files(directory) {
  const result = [];
  for (const entry of await readdir(directory, { withFileTypes: true })) {
    // Installed as a document (CMakeLists.txt), not served.
    if (entry.name === "THIRD_PARTY_NOTICES.md") continue;
    if (entry.name === ".vite" || entry.name === ".assets") continue;
    const path = resolve(directory, entry.name);
    if (entry.isDirectory()) result.push(...(await files(path)));
    else if (entry.isFile()) result.push(relative(next, path));
  }
  return result;
}

const assets = (await files(next)).sort();
await writeFile(resolve(next, ".assets"), `${assets.join("\n")}\n`);

// The sheet engine and the page code that draws a sheet with it are
// installed beside the binary (CMakeLists.txt), not embedded in it: they
// are copied after the list of embedded assets is written, with the
// engine's licences.
const sheet = resolve(next, "share/sheet");
const engine = resolve(root, "node_modules/@ironcalc/wasm-xlsx");
await cp(resolve(root, "sheet"), sheet, { recursive: true });
for (const name of [
  "wasm.js",
  "wasm_bg.wasm",
  "snippets",
  "LICENSE-MIT",
  "LICENSE-Apache-2.0",
  "THIRD-PARTY-NOTICES.md",
])
  await cp(resolve(engine, name), resolve(sheet, name), { recursive: true });

// The binary embeds the `.gz` beside each text asset and serves it as is;
// images and fonts are already compressed and stay raw.
const text = new Set([".html", ".js", ".css", ".json", ".webmanifest", ".svg"]);
// The manifest names the bytes each `.gz` was made from, so the embed can
// refuse a leftover one; file times do not survive an artifact download.
const gzipped = {};
for (const asset of assets) {
  if (!text.has(extname(asset))) continue;
  const path = resolve(next, asset);
  const bytes = await readFile(path);
  await writeFile(`${path}.gz`, gzipSync(bytes, { level: 9 }));
  gzipped[asset] = createHash("sha256").update(bytes).digest("hex");
}
await writeFile(resolve(next, ".gzip-manifest.json"), JSON.stringify(gzipped));
// The host sends a sheet file's `.gz` to a client that takes gzip.
for (const name of await files(sheet))
  if ([".js", ".css", ".wasm"].includes(extname(name)))
    await writeFile(
      resolve(next, `${name}.gz`),
      gzipSync(await readFile(resolve(next, name)), { level: 9 }),
    );
await writeFile(resolve(next, ".build-inputs.json"), JSON.stringify(inputs));

await rm(previous, { recursive: true, force: true });
try {
  await rename(current, previous);
} catch (error) {
  if (error.code !== "ENOENT") throw error;
}
try {
  await rename(next, current);
} catch (error) {
  try {
    await rename(previous, current);
  } catch {}
  throw error;
}
await rm(previous, { recursive: true, force: true });
