// A relocatable source bundle; vendor/libjuice contains the exact patched MPL sources we build.
import fs from "node:fs/promises";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import { spawnSync } from "node:child_process";

const here = path.dirname(fileURLToPath(import.meta.url));
const outArg = process.argv[2];
if (!outArg || process.argv.length !== 3) throw new Error("Usage: node bundle.mjs <out folder>");
const out = path.resolve(outArg);
if (out === here || out.startsWith(here + path.sep) || here.startsWith(out + path.sep))
  throw new Error("Output must be outside the source folder");
await fs.mkdir(out, { recursive: true });
const realHere = await fs.realpath(here), realOut = await fs.realpath(out);
if (realHere === realOut || realOut.startsWith(realHere + path.sep) || realHere.startsWith(realOut + path.sep))
  throw new Error("Output must be outside the source folder");
for (const entry of await fs.readdir(here, { withFileTypes: true })) {
  if (["src", "third_party", "tests"].includes(entry.name) ||
      /\.(h|hpp|mjs|md|txt)$/.test(entry.name) && entry.isFile()) {
    await fs.cp(path.join(here, entry.name), path.join(out, entry.name),
      { recursive: true, filter: from => !path.basename(from).startsWith("build.") });
  }
}
for (const license of [path.join(here, "LICENSE"), path.resolve(here, "../LICENSE")]) {
  if (await fs.stat(license).then(s => s.isFile(), () => false)) {
    await fs.copyFile(license, path.join(out, "LICENSE"));
    break;
  }
}
const vendor = path.join(out, "vendor");
await fs.mkdir(vendor, { recursive: true });
if (await fs.stat(path.join(here, "vendor")).then(s => s.isDirectory(), () => false)) {
  await fs.cp(path.join(here, "vendor"), vendor, { recursive: true });
} else {
  const link = path.resolve(here, "../../../desktop/native/link");
  const { extractVerifiedSource } = await import(pathToFileURL(path.join(link, "verified-source.mjs")));
  const sources = [
    ["libjuice-1.7.4", "libjuice",
      "https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz",
      "95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798"],
  ];
  for (const [name, destination, url, hash] of sources) {
    // A cached archive is still verified before extraction; extracted trees are never trusted as pins.
    let data;
    for (const cache of [vendor, path.resolve(link, "../vendor")]) {
      try { data = await fs.readFile(path.join(cache, name + ".tar.gz")); break; } catch {}
    }
    if (!data) {
      const response = await fetch(url, { signal: AbortSignal.timeout(60000) });
      if (!response.ok) throw new Error(`Source download failed: ${response.status}`);
      data = Buffer.from(await response.arrayBuffer());
    }
    await extractVerifiedSource(vendor, name, data, hash);
    await fs.rm(path.join(vendor, destination), { recursive: true, force: true });
    await fs.rename(path.join(vendor, name), path.join(vendor, destination));
  }
  // Only what we build and its licence.
  for (const name of await fs.readdir(path.join(vendor, "libjuice")))
    if (!["src", "include", "LICENSE"].includes(name)) await fs.rm(path.join(vendor, "libjuice", name), { recursive: true });
  await fs.rm(path.join(vendor, "libjuice-1.7.4.tar.gz"), { force: true });
  await fs.cp(path.join(link, "src"), path.join(vendor, "link"), {
    recursive: true, filter: from => path.basename(from) !== "broker-addon.cpp" });
  await fs.cp(path.join(link, "patch-libjuice.cmake"), path.join(vendor, "patch-libjuice.cmake"));
  await fs.writeFile(path.join(vendor, "THIRD_PARTY.md"),
    "# Third-party code in this bundle\n\n" +
    "- `vendor/libjuice/`: libjuice 1.7.4 (MPL-2.0, its `LICENSE` beside it), from\n" +
    "  https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz\n" +
    "  (SHA-256 95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798). Modified by\n" +
    "  `vendor/patch-libjuice.cmake` (a relay-only mode and a fixed ICE role); the modified files are\n" +
    "  these sources (MPL-2.0 section 3.2).\n" +
    "- `third_party/monocypher/`: Monocypher 4.0.2, unmodified (BSD-2-Clause, or CC0 at your choice;\n" +
    "  `LICENSE.md` beside it).\n" +
    "- `third_party/omc/`: libomc's room relay (`room_relay.c` and the headers it needs), with a restart fix\n" +
    "  (MIT OR Apache-2.0, both licences beside it; the commit is in its `README.md`).\n" +
    "- `vendor/link/`: YouGame's direct-link code, MIT like the rest of this library.\n");
  const patch = path.join(vendor, "apply-patch.cmake");
  const cmakePath = p => p.split(path.sep).join("/");
  await fs.writeFile(patch,
    `include("${cmakePath(path.join(vendor, "patch-libjuice.cmake"))}")\n` +
    `yg_patch_libjuice("${cmakePath(path.join(vendor, "libjuice"))}")\n`);
  const result = spawnSync("cmake", ["-P", patch], { stdio: "inherit" });
  await fs.rm(patch);
  if (result.error) throw result.error;
  if (result.status !== 0) throw new Error("libjuice patch failed");
}
console.log("Source bundle ready");
