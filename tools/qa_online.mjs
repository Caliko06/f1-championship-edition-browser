// Two pages of the browser build in one multiplayer room (web/serve.py /room), each with its own fresh browser profile
// and its own step list, played at the same time. Prints one JSON line; logs and pictures in <out dir>.
//   OUT=<dir> node tools/qa_online.mjs <base url> <host steps|scenario> [<join steps>]   (OUT default qa-out)
//   JOIN_BASE=<url>  the joiner's page from another base (same server as localhost: tools/shaped.py gives it its own link)
// Steps (comma separated, KEY*n repeats), as in tools/qa.mjs:
//   Enter z ArrowDown x  a key once the screen is quiet;  pick:Name  @regex  (EBOOT menus: "[qa] menu" lines)
//   wait:S               wait S seconds
//   svml:regex           until ONLINE.BIN opens a matching SVML page ("[qa] svml", F1CE_QA_ONLINE)
//   log:regex            until a console line of this page matches;  peer:regex  the same for the other page
//   members:N            until the room's member list (the relay's own frames, "[net] room members") names N players
//   race:MASTER|CLIENT   until this page is in the race: StartRace.svml loaded and the guest's net state is at the grid
//   green:MASTER|CLIENT  until the start lights go green: master EvilE3Hack143 -> RunningRace, client -> CLSTATE_RACING
//   hold:key             press a key and keep it down (z = cross = throttle) until the page ends
//   moving:V             until a car goes faster than V m/s ("[qa] online car", F1CE_QA_ONLINE); the probe cannot
//                        tell the AI's car, so the human check is the picture: own cockpit, lap timer, Throttle lamp
//   shot:name            a picture now (<out>/online-<page>-<name>.jpg)
// Scenarios: open (ONLINE.BIN in the room), lobby (both in the LAN lobby), race (host START RACE -> both at the grid,
// the lights go green, each page holds its throttle and the cars move).
import fs from "fs";
import { open, watch, sleep, steps as expand, qaState, now as clock, makeFail, driver } from "./_browser.mjs";

// The seeded picker is already on its first ready profile. GP relaunches into ONLINE.BIN and auto-logs into LAN.
const BOOT = "wait:12,Enter,@LoadProfile,pick:LoadProfile,@SinglePlayer";
const ONLINE = `${BOOT},pick:MultiPlayer`;
const CONNECTED = "log:boot ONLINE.BIN,log:\\[net\\] joined WebSocket room";
const lan = {
  host: `${ONLINE},pick:mpGP,pick:mpT1,${CONNECTED}`,
  join: `${BOOT},peer:\\[net\\] lobby ready.*MasterLobby,pick:MultiPlayer,pick:mpLive,${CONNECTED}`,
};
// The host's lobby menu is EDIT SETTINGS | GAME DETAILS | CHAT | VIEW WING MIRRORS | SELECT TEAM | START RACE (the
// joiner gets the same list without START RACE), the cursor starts on row 1: START RACE is five rows down, then z
// (cross). A page is IN THE RACE when the guest itself says so, not when a picture looks like a circuit:
//   * the online image loads HOST_SVML/Local/StartRace.svml (the race-start page), and
//   * its net state machine reaches the grid after the circuit loads: the master e_kNeS_SetRaceStartTime (the state
//     that sets the race start time, entered once every client closed its start overlay) and a client
//     CLSTATE_SYNC10_FINALGAMERUNNINGCHECKS (its last check before CLSTATE_RACING).
// The probe on the guest's net state logger 0x2CB68C (runtime/hle_online_qa.cpp, F1CE_QA_ONLINE) prints every
// transition, "[qa] online grid MASTER <prev> ->-> <next>" and, for a client, a two-line message that the console
// reports as two lines: the harness joins them back before matching. The draw count is NOT a race signal: the lobby
// list draws as much as the circuit does (4620 vs 4164 measured 2026-12-02).
const START = "ArrowDown*5,z";
// Lights out: the master leaves SetRaceStartTime once its predicate 0x2E9EF8 stored net now + 3000 as the start time
// (EvilE3Hack143), then RunningRace; a client races once net now >= that time and the master is past state 0x1E.
const GREEN = { MASTER: /EvilE3Hack143 ->-> e_kNeS_RunningRace/, CLIENT: /->-> CLSTATE_RACING/ };
const DRIVE = (lag) => `green:%,wait:${lag},hold:z,moving:10,wait:12,shot:drive`;
const RACE_STATE = {
  MASTER: /MASTER\s+.*e_kNeS_(SetRaceStartTime|EvilE3Hack143|RunningRace)/,
  CLIENT: /CLIENT\s+.*CLSTATE_(SYNC10|WaitToSeeStartOverlayComplete|RACING)/,
};
const SCENARIOS = {
  open: [`${lan.host},wait:40,shot:online`],
  lobby: [`${lan.host},svml:MasterLobby,members:2,shot:lobby`,
          `${lan.join},svml:PeerLobby,members:2,shot:lobby`],
  race: [`${lan.host},svml:MasterLobby,members:2,peer:svml .*PeerLobby,wait:5,shot:lobby,${START},race:MASTER,members:2,wait:3,shot:race,${DRIVE(0).replace("%", "MASTER")}`,
         `${lan.join},svml:PeerLobby,members:2,shot:lobby,race:CLIENT,members:2,wait:3,shot:race,${DRIVE(10).replace("%", "CLIENT")}`],
};
const [base, hostArg, joinArg] = process.argv.slice(2), outDir = process.env.OUT || "qa-out";
if (!base || !hostArg) { console.error("usage: node tools/qa_online.mjs <base url> <host steps|scenario> [join steps]"); process.exit(2); }
const lists = SCENARIOS[hostArg] || [hostArg, joinArg].filter(Boolean);
const query = ["F1CE_SKIP_INTRO=1", "F1CE_LANGUAGE=english", "F1CE_LUA_LOG=1", "F1CE_QA_ONLINE=1", process.env.QUERY || ""].filter(Boolean).join("&");
const STEP_S = +(process.env.STEP_S || 180);
fs.mkdirSync(outDir, { recursive: true });
const pages = [], T0 = Date.now();

async function run(name, steps, idx) {
  const st = { ...qaState(), name, svml: [], gridAll: "", draws: 0, cars: {} };
  st.t0 = T0;   // one clock for both pages: a run's secs is wall time since the harness started
  pages[idx] = st;
  const now = () => clock(st), fail = makeFail(st);
  // two games of disc data must not fill a nearly full disk (ENOSPC in the logs)
  const { browser, page } = await open(["--disk-cache-size=1048576"]);
  st.browser = browser;
  // the log is appended as it happens: a run that dies (page crash, ENOSPC, a harness timeout) still leaves what the
  // guest printed, and a run in flight can be followed from the file
  const logf = fs.createWriteStream(`${outDir}/online-${name}.log`, { flags: "a" });
  const say = (line) => { st.log.push(line); if (!logf.writableEnded) logf.write(line + "\n"); };   // the page can still print after [end] closed the file
  watch(page, (_, t) => {
    say(`${now()} ${t}`);
    let r;
    if ((r = /^\[qa\] (menu|select) (.*)@(.*)/.exec(t))) { st.screens.push({ what: r[1], items: r[2].split("|"), cur: r[3] }); st.lastScreenAt = Date.now(); }
    else if ((r = /^\[qa\] svml (.*)/.exec(t))) { st.svml.push(r[1]); st.lastScreenAt = Date.now(); }
    else if ((r = /^\[qa\] online grid (.*)/.exec(t))) { st.gridAll += `${st.gridAll ? " | " : ""}${r[1]}`; st.lastScreenAt = Date.now(); }
    else if ((r = /^\s+->->\s+(.*)/.exec(t))) st.gridAll += ` ->-> ${r[1].trim()}`;   // the client probe's second line
    else if ((r = /^\[perf\] g .* draws=(\d+)/.exec(t))) st.draws = Math.max(st.draws, +r[1]);
    else if ((r = /^\[qa\] online car (\w+) v=([\d.]+)/.exec(t))) {   // per car: top speed, first time over 10 m/s
      const car = (st.cars[r[1]] ||= { top: 0, from: null });
      car.top = Math.max(car.top, +r[2]);
      if (car.from === null && +r[2] > 10) car.from = now();
    }
    else if ((r = /^\[net\] room members: (.*)/.exec(t))) st.members = r[1].split(", ").filter(Boolean);
    else if (/\[net\] lost the connection to the room/.test(t)) fail("net", { line: t.slice(0, 300) });
    else if (/FATAL|Aborted|RuntimeError|unreachable|Could not load/.test(t)) fail("crash", { line: t.slice(0, 300) });
  }, (e) => fail("crash", { line: e.message.slice(0, 300) }));
  const d = driver(page, st, { outDir, name: `online-${name}`, say, snap: (n, key) => shot(`k${n}-${key}`), snapMs: 1500 });
  const shot = (tag) => d.shoot(`${outDir}/online-${name}-${tag}.jpg`, { type: "jpeg", quality: 50 });
  const until = (cond, what) => d.until(cond, STEP_S, what);
  await page.goto(`${(idx && process.env.JOIN_BASE) || base}?${query}&F1CE_NET_NAME=${name}${process.env.F1CE_SITE_KEY ? `&key=${process.env.F1CE_SITE_KEY}` : ""}`, { waitUntil: "load", timeout: 60000 })
    .catch((e) => fail("load", { line: e.message }));
  for (const step of expand(steps)) {
    if (st.failure) break;
    say(`${now()} [step] ${step}`);
    if (step.startsWith("@")) {
      const re = new RegExp(step.slice(1)), from = Math.max(0, st.screens.length - 1), seen = () => st.screens.slice(from).some((s) => re.test(s.items.join("|")));
      for (const end = Date.now() + STEP_S * 1000; !seen() && !st.failure;) {
        if (Date.now() > end) { fail("stuck", { step }); break; }
        await d.quiet(); await sleep(1500); if (!seen()) await d.press("z");
      }
    } else if (step.startsWith("pick:")) {
      if (!(await d.pick(step.slice(5), STEP_S))) break;
    } else if (step.startsWith("wait:")) await sleep(+step.slice(5) * 1000);
    else if (step.startsWith("svml:")) {   // the page on screen, or one opened from now on, matches (a key's page loads within its press)
      const re = new RegExp(step.slice(5)), from = Math.max(0, st.svml.length - 1);
      await until(() => st.svml.slice(from).some((s) => re.test(s)), step);
    }
    else if (step.startsWith("log:")) { const re = new RegExp(step.slice(4)); await until(() => st.log.some((l) => !/^\S+ \[(step|key)\]/.test(l) && re.test(l)), step); }
    else if (step.startsWith("peer:")) { const re = new RegExp(step.slice(5)); await until(() => pages.some((p) => p && p !== st && p.log.some((l) => re.test(l))), step); }
    else if (step.startsWith("members:")) await until(() => (st.members?.length || 0) >= +step.slice(8), step);   // the room's own member list names this many players
    else if (step.startsWith("race:")) {   // this page is in the race: the start page loaded and the guest is at the grid
      const re = RACE_STATE[step.slice(5)];
      if (!re) { fail("harness", { step }); break; }
      await until(() => st.svml.some((s) => /StartRace/.test(s)) && re.test(st.gridAll), step);
    }
    else if (step.startsWith("green:")) {
      const re = GREEN[step.slice(6)];
      if (!re) { fail("harness", { step }); break; }
      await until(() => re.test(st.gridAll), step);
    }
    else if (step.startsWith("hold:")) { const key = step.slice(5); say(`${now()} [key] ${key} down`); await page.keyboard.down(key); }
    else if (step.startsWith("moving:")) { const v = +step.slice(7); await until(() => Object.values(st.cars).some((c) => c.top > v), step); }
    else if (step.startsWith("shot:")) await shot(step.slice(5));
    else { await d.quiet(); await d.press(step); }
  }
  await shot("end");
  logf.write(`${now()} [end]\n`); logf.end();
  st.done = true;
}

// STAGGER=<s>: start the second page this many seconds after the first. Two games at once need ~2.5 GB each; on a box
// that is already busy, starting the joiner while the host boots is what gets a browser killed. The host waits for the
// joiner on a gate (peer:/members:), so staggering costs nothing but wall time.
const STAGGER = +(process.env.STAGGER || 0);
try {
  await Promise.all(lists.map((steps, i) => (i && STAGGER ? sleep(STAGGER * 1000).then(() => run("join", steps, i)) : run(i === 0 ? "host" : "join", steps, i))));
} finally {
  for (const p of pages) if (p?.browser) await p.browser.close().catch((e) => console.error(`online: ${p.name} browser close: ${e.message}`));
}
const pick = (p, re) => p.log.filter((l) => re.test(l)).map((l) => l.replace(/^\S+ /, "").slice(0, 160));
const res = { ok: pages.every((p) => !p.failure), secs: clock(pages[0]), pages: pages.map((p) => ({   // secs: wall time since T0
  name: p.name, ok: !p.failure, ...(p.failure || {}), svml: [...new Set(p.svml)].slice(-12),
  net: pick(p, /(net\]? (joined|room members)|net: (lost|cannot|could not))|exitspawn|boot (ONLINE|EBOOT)/).slice(-8),
  room: p.members || [], race: p.gridAll.slice(-400), draws: p.draws, cars: p.cars })) };
console.log(JSON.stringify(res));
process.exit(res.ok ? 0 : 1);
