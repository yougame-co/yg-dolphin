// Self-test the public CLI with the Go reference handler, including actual
// child process crashes after reservation, during voting and after commit.
// SPDX-License-Identifier: MIT OR Apache-2.0
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import path from "node:path";

const dir = mkdtempSync(path.join(tmpdir(), "kit-pool-"));
const test = path.join(dir, process.platform === "win32" ? "host.exe" : "host");
try {
  execFileSync("go", ["test", "-c", "-o", test, "./poolhost"], {
    cwd: path.resolve(import.meta.dirname, "../../matchmaker"), stdio: "inherit",
  });
  execFileSync(process.execPath, [
    path.resolve(import.meta.dirname, "../bin/kit-mm.mjs"), "--target", "pool",
    "--matchmaker", "http://127.0.0.1", "--pool-fixture", path.resolve(import.meta.dirname, "pool-fixture.mjs"),
  ], { cwd: dir, env: { ...process.env, KIT_POOL_TEST: test }, stdio: "inherit" });
  const report = JSON.parse(readFileSync(path.join(dir, "kit-mm-report.json")));
  assert.equal(report.ok, true);
  assert.equal(report.results.length, 2);
  for (const r of report.results) assert.match(r.detail, /3 restarts/);
} finally {
  rmSync(dir, { recursive: true, force: true });
}
