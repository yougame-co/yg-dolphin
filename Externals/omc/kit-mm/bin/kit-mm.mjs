#!/usr/bin/env node
// kit-mm: checks that a matchmaker follows the open matchmaker protocol's rules. See kit-mm/README.md.
import fs from "node:fs";
import { pathToFileURL } from "node:url";
import { POOL_CHECKS, runPool } from "../lib/pool.mjs";
import { runKit, table, CHECKS } from "../lib/kit.mjs";

const HELP = `kit-mm --matchmaker <base URL> [options]

  --matchmaker <url>   the matchmaker's base URL (its issuer.json "matchmaker"); for --target yougame, the site
                       (https://staging.yougame.co; never production)
  --target <omc|yougame|pool>  the wire to speak (default omc); yougame: YouGame's queue, see kit-mm/YOUGAME.md
  --pool-fixture <file>  pool: local module for guest registration and disposable host restarts
  --game <name>        yougame: the listing to queue for (its address name, e.g. project-rollback); YouGame takes
                       the declaration from the listing, so the kit registers none
  --pool-name <name>   yougame: the listing pool's name, when the mode has more than one
  --declaration <hash> yougame: sent along as the declaration (YouGame does not read it)
  --mode <id>          the mode to queue in (default: 1v1, or unranked for yougame)
  --issuer <url>       issuer.json URL (default: <origin>/.well-known/omc/issuer.json)
  --channel <name>     private channel prefix (default: test-kitmm-<random>); every check adds its own suffix
  --profile <id>       profile id to queue under (default: kitmm-toy@0)
  --fingerprint <hex>  use this fingerprint instead of a random one per check
  --seats <split>      OMC1 seats by computer, e.g. 2+1+1 (issuer, match, ticket checks)
  --only <a,b>         run only these checks (or groups: rule2, auth, reconnect, ...)
  --offer <s>          how long a pairing that should happen may take (default 5)
  --hold <s>           how long the kit waits to say a pairing did not happen (default 4)
  --json <file>        where to write the JSON report (default: kit-mm-report.json)
  --verbose            log every request and message
  --list               list the checks

Exit 0 only when every FAIL-level check passes. Uses throwaway guest keys. Rooms pool registration needs the listing owner fixture.`;

const args = process.argv.slice(2);
const get = (k) => {
  const i = args.indexOf(k);
  return i >= 0 ? args[i + 1] : undefined;
};
if (args.includes("--help") || args.includes("-h")) {
  console.log(HELP);
  process.exit(0);
}
if (args.includes("--list")) {
  for (const [id, lvl, t] of [...CHECKS, ...POOL_CHECKS])
    console.log(`${lvl.replace("*", "").padEnd(5)} ${id.padEnd(28)} ${t}`);
  process.exit(0);
}
const matchmaker = get("--matchmaker");
if (!matchmaker) {
  console.error(HELP);
  process.exit(2);
}

const target = get("--target") ?? "omc";
if (!["omc", "yougame", "pool"].includes(target)) {
  console.error(`unknown --target ${target}: omc, yougame or pool`);
  process.exit(2);
}
if (target === "yougame" && !get("--game")) {
  console.error("--target yougame needs --game <listing address name>");
  process.exit(2);
}
if (target === "yougame" && /^https?:\/\/((www\.)?yougame\.co|yougame\.lrosias\.workers\.dev)(\/|:|$)/.test(matchmaker)) {
  console.error(
    "refusing production: run the kit against https://staging.yougame.co (agents never test on yougame.co)",
  );
  process.exit(2);
}

const verbose = args.includes("--verbose");
const jsonPath = get("--json") ?? "kit-mm-report.json";
const options = {
  matchmaker,
  issuer: get("--issuer"),
  target: get("--target") ?? "omc",
  declaration: get("--declaration"),
  game: get("--game"),
  poolName: get("--pool-name"),
  ...(get("--mode") ? { mode: get("--mode") } : {}),
  ...(get("--channel") ? { channel: get("--channel") } : {}),
  ...(get("--profile") ? { profile: get("--profile") } : {}),
  fingerprint: get("--fingerprint"),
  seats: get("--seats"),
  only: get("--only")?.split(",").filter(Boolean) ?? null,
  ...(get("--offer") ? { offer: Number(get("--offer")) * 1000 } : {}),
  ...(get("--hold") ? { hold: Number(get("--hold")) * 1000 } : {}),
  log: verbose ? (m) => console.error(`  ${m}`) : () => {},
  onResult: (r) =>
    console.error(
      `${r.status.padEnd(6)} ${r.id}${r.detail ? `: ${r.detail}` : ""}`,
    ),
};
const report = target === "pool"
  ? await runPool(options, get("--pool-fixture") ? await import(pathToFileURL(get("--pool-fixture"))) : {})
  : await runKit(options);
console.log("\n" + table(report));
fs.writeFileSync(jsonPath, JSON.stringify(report, null, 2) + "\n");
console.log(`JSON report: ${jsonPath}`);
process.exit(report.ok ? 0 : 1);
