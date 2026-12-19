// Only ever kill the loopback test child we started. Its snapshot survives.
// SPDX-License-Identifier: MIT OR Apache-2.0
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createInterface } from "node:readline";
import path from "node:path";

let child;
export async function close() {
  if (child && child.exitCode === null && child.signalCode === null) {
    const exited = once(child, "exit");
    child.kill("SIGKILL");
    await exited;
  }
  child = undefined;
}

export async function register({ n, owners, keys }) {
  child = spawn(process.env.KIT_POOL_TEST, ["-test.run=^TestKitHTTP$", "--", "kit-http"], {
    stdio: ["pipe", "pipe", "inherit"],
  });
  const lines = createInterface({ input: child.stdout });
  const ready = once(lines, "line", { signal: AbortSignal.timeout(5000) });
  child.stdin.write(JSON.stringify({ path: path.resolve("snapshot-" + n), owners, keys }) + "\n");
  const [url] = await ready;
  if (!url.startsWith("http://127.0.0.1:")) throw new Error("loopback host failed to start");
  return url;
}

export async function restart(config) {
  if (!child || child.exitCode !== null || child.signalCode !== null) throw new Error("host already exited");
  await close();
  return register(config);
}
