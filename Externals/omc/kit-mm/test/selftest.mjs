// Self-test: the kit against the good fake matchmaker (everything passes) and against each broken variant (the
// check aimed at that fault must catch it), then --target yougame against the fake's YouGame flavor. Runs every
// variant at once, each on its own fake. About two minutes.
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { startFake, BREAKS } from "../fake/fakemm.mjs";
import { runKit } from "../lib/kit.mjs";

const here = path.dirname(fileURLToPath(import.meta.url));

// The check each broken variant must turn red (WARN for the reconnect ones, which are WARN-level).
const EXPECT = {
  timer: ["rule1.no-timer", "FAIL"],
  "one-side-limits": ["rule2.require-both-sides", "FAIL"],
  "prefer-refuses": ["rule3.lone-pair", "FAIL"],
  "ignore-channel": ["rule4.pool-first", "FAIL"],
  "go-alone": ["match.basic", "FAIL"],
  "reset-wait": ["rule5.wait-kept", "FAIL"],
  "proposal-leaks": ["proposal.names-nobody", "FAIL"],
  "bad-ticket-key": ["go.ticket", "FAIL"],
  "ticket-seats": ["go.ticket", "FAIL"],
  "reused-secret": ["go.secret", "FAIL"],
  "no-replay-check": ["auth.replay", "FAIL"],
  "no-url-check": ["auth.wrong-url", "FAIL"],
  "no-time-check": ["auth.stale-time", "FAIL"],
  "skew-no-time": ["auth.skew-answer", "FAIL"],
  "no-key-check": ["auth.other-key", "FAIL"],
  "socket-anyone": ["auth.socket-other", "FAIL"],
  "act-as-any": ["auth.act-as-other", "FAIL"],
  "pause-drops": ["pause.resume", "FAIL"],
  "didnt-start-drops": ["didnt-start.returns-others", "FAIL"],
  "no-reconnect": ["reconnect.keeps-place", "WARN"],
};
for (const b of Object.keys(BREAKS))
  if (!EXPECT[b]) throw new Error(`no expectation for break ${b}`);

const vec = spawnSync(process.execPath, [path.join(here, "vectors.test.mjs")], {
  encoding: "utf8",
});
process.stdout.write(vec.stdout + vec.stderr);
let bad = vec.status !== 0;

const variants = [null, ...Object.keys(BREAKS)];
const runs = await Promise.all(
  variants.map(async (b) => {
    const fake = await startFake({ breaks: b ? [b] : [] });
    try {
      return { b, report: await runKit({ matchmaker: fake.url }) };
    } finally {
      await fake.close();
    }
  }),
);

const summary = [];
for (const { b, report } of runs) {
  const red = report.results
    .filter((r) => r.status !== "PASS")
    .map((r) => `${r.id}=${r.status}`);
  if (!b) {
    const ok = report.ok && red.length === 0;
    if (!ok) bad = true;
    summary.push({
      variant: "good",
      ok,
      caught: "-",
      other: red.join(" ") || "-",
      exitOk: report.ok,
    });
    continue;
  }
  const [id, want] = EXPECT[b];
  const got = report.results.find((r) => r.id === id);
  const caught = got?.status === want;
  const exitRight = want === "FAIL" ? !report.ok : report.ok;
  if (!caught || !exitRight) bad = true;
  summary.push({
    variant: b,
    ok: caught && exitRight,
    caught: `${id}=${got?.status}`,
    other: red.filter((x) => !x.startsWith(id + "=")).join(" ") || "-",
    exitOk: report.ok,
  });
}

const w = Math.max(...summary.map((s) => s.variant.length));
console.log(
  `\n${"VARIANT".padEnd(w)}  OK    KIT EXIT  CAUGHT BY                          ALSO NOT PASS`,
);
for (const s of summary)
  console.log(
    `${s.variant.padEnd(w)}  ${(s.ok ? "yes" : "NO").padEnd(4)}  ${String(s.exitOk ? 0 : 1).padEnd(8)}  ${s.caught.padEnd(33)}  ${s.other}`,
  );

// --target yougame against the fake's YouGame flavor (signed POST /api/omc/queue, signed socket upgrade, `expires`,
// signedTicket, 4001/4002, honours nothing optional): every check has a set outcome, and broken variants are still
// caught through the adapter.
const YG = {
  PASS: "issuer match.basic proposal.names-nobody go.ticket rule1.no-timer rule4.pool-first rule5.decline rule5.timeout auth.replay auth.wrong-url auth.stale-time auth.skew-answer auth.other-key auth.socket-other auth.act-as-other pause.resume didnt-start.returns-others reconnect.keeps-place reconnect.replays-proposal reconnect.replays-go",
  WARN: "go.secret",
  SKIP: "rule2.require-both-sides rule2.maxgap-stricter rule3.lone-pair rule3.prefer-ranks rule5.wait-kept",
};
const YG_CAUGHT = {
  "bad-ticket-key": "go.ticket",
  "go-alone": "match.basic",
  "no-replay-check": "auth.replay",
  "no-key-check": "auth.other-key",
  "no-time-check": "auth.stale-time",
  "no-url-check": "auth.wrong-url",
  "socket-anyone": "auth.socket-other",
  "no-reconnect": ["reconnect.keeps-place", "WARN"],
};
const ygWant = Object.fromEntries(
  Object.entries(YG).flatMap(([st, ids]) => ids.split(" ").map((id) => [id, st])),
);
const ygRuns = await Promise.all(
  [null, ...Object.keys(YG_CAUGHT)].map(async (b) => {
    const fake = await startFake({ flavor: "yougame", breaks: b ? [b] : [] });
    try {
      return {
        b,
        report: await runKit({
          matchmaker: fake.url,
          target: "yougame",
          game: "kit-game",
          mode: "unranked",
        }),
      };
    } finally {
      await fake.close();
    }
  }),
);
for (const { b, report } of ygRuns) {
  let ok;
  let what;
  if (!b) {
    const wrong = report.results
      .filter((r) => ygWant[r.id] !== r.status)
      .map((r) => `${r.id}=${r.status} (want ${ygWant[r.id]})`);
    ok = !wrong.length && report.results.length === Object.keys(ygWant).length;
    what = wrong.join(" ") || "every check as expected";
  } else {
    const [id, want] = [YG_CAUGHT[b]].flat().concat("FAIL");
    const got = report.results.find((r) => r.id === id)?.status;
    ok = got === want && (want !== "FAIL" || !report.ok);
    what = `${id}=${got}`;
  }
  if (!ok) bad = true;
  console.log(`yougame ${(b ?? "good").padEnd(15)} ${ok ? "ok " : "NO "} ${what}`);
}

// The CLI itself: exit code and JSON file, against a good fake and a broken one.
const tmp = fs.mkdtempSync(path.join(process.env.TMPDIR ?? "/tmp", "kitmm-"));
for (const [b, want] of [
  [null, 0],
  ["timer", 1],
]) {
  const fake = await startFake({ breaks: b ? [b] : [] });
  const out = path.join(tmp, `${b ?? "good"}.json`);
  const r = await new Promise((resolve) => {
    import("node:child_process").then(({ spawn }) => {
      const p = spawn(
        process.execPath,
        [
          path.join(here, "../bin/kit-mm.mjs"),
          "--matchmaker",
          fake.url,
          "--only",
          "issuer,rule1",
          "--json",
          out,
        ],
        { stdio: "ignore" },
      );
      p.on("exit", (code) => resolve(code));
    });
  });
  await fake.close();
  const j = JSON.parse(fs.readFileSync(out, "utf8"));
  const ok = r === want && j.ok === (want === 0) && j.results.length === 2;
  if (!ok) bad = true;
  console.log(
    `CLI against ${b ?? "good"} fake: exit ${r} (want ${want}), JSON ${j.results.length} results: ${ok ? "ok" : "WRONG"}`,
  );
}
fs.rmSync(tmp, { recursive: true, force: true });

console.log(bad ? "\nSELF-TEST FAILED" : "\nself-test passed");
process.exit(bad ? 1 : 0);
