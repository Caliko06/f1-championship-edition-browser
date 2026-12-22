// The multiplayer room of runtime/hle_net.cpp, transport-agnostic: a port of web/serve.py's Room, frame for frame.
// The Worker's Durable Object (worker.mjs RoomObject) and deploy/dev_server.mjs both drive this one class, so a local
// run exercises the code that is deployed.
//
// Frame: u32 little-endian length (type byte + body), u8 type, body. One WebSocket binary message carries one frame.

export const ROOM_MAGIC = 0x45433146, ROOM_VERSION = 1, SUBNET = 0x0a0d2500;
export const F_HELLO = 1, F_WELCOME = 2, F_REJECT = 3, F_MEMBERS = 4, F_PACKET = 5, F_READY = 6, F_START = 7;
export const F_SIGNAL = 8, F_PRESENCE = 9, F_PING = 10, F_PONG = 11, F_VOTE = 12, F_TRACK = 13, F_ROLE = 14;
export const CHILL_CAL_IDS = [1, 3, 7, 8, 9, 15, 17, 18];
export const CAL_TO_TRACK = { 1: "bahrain", 3: "melbourne", 7: "monaco", 8: "silverstone", 9: "canada", 15: "monza", 17: "suzuka", 18: "brazil" };
export const TRACK_TO_CAL = Object.fromEntries(Object.entries(CAL_TO_TRACK).map(([k, v]) => [v, Number(k)]));
// F_SIGNAL: {u32 addr, u8 kind 1..4 (offer, answer, candidate, bye), payload <= 8192}; at most 64 per 10 s per member.
export const SIGNAL_MAX_PAYLOAD = 8192, SIGNAL_MAX_PER_WINDOW = 64, SIGNAL_WINDOW_MS = 10_000;
// F_PRESENCE: 0 booting, 1 in lobby (the default, so legacy clients behave as before), 2 racing. A booting member
// counts as booting for at most BOOT_CAP_MS.
export const PRESENCE_BOOTING = 0, PRESENCE_LOBBY = 1, PRESENCE_RACING = 2, BOOT_CAP_MS = 20_000;
export const READY_COUNTDOWN_MS = 30_000, READY_ALL_MS = 3_000;
export const ROOM_MAX = 11, HELLO_TIMEOUT_MS = 10_000;
const K_DGRAM = 1, K_SYN = 2, K_SYNACK = 3, BROADCAST = 0xffffffff;
const HOST_BEACON_TTL_MS = 15_000, HOST_BEACON_MAX = 8;
const enc = new TextEncoder(), dec = new TextDecoder();

export function frame(type, body = new Uint8Array(0)) {
  const out = new Uint8Array(5 + body.length);
  new DataView(out.buffer).setUint32(0, body.length + 1, true);
  out[4] = type;
  out.set(body, 5);
  return out;
}

const u32 = (...values) => {
  const out = new Uint8Array(values.length * 4), view = new DataView(out.buffer);
  values.forEach((v, i) => view.setUint32(i * 4, v >>> 0, true));
  return out;
};
const cat = (...parts) => {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
};
const cstr = (bytes) => dec.decode(bytes.subarray(0, bytes.indexOf(0) < 0 ? bytes.length : bytes.indexOf(0)));
const padded = (text, n) => { const out = new Uint8Array(n); out.set(enc.encode(text).subarray(0, n)); return out; };
export const ipStr = (a) => `${a >>> 24}.${(a >>> 16) & 255}.${(a >>> 8) & 255}.${a & 255}`;

// Positive milliseconds from an env string/number, else the fallback.
const positiveMs = (raw, fallback) => (Number.isFinite(Number(raw)) && Number(raw) > 0 ? Number(raw) : fallback);

export class RoomCore {
  constructor(password = "", log = console.log, onChange = null, opts = {}) {
    this.password = password;
    this.log = log;
    this.onChange = onChange;
    this.members = [];   // joined members, in join order (the member list order)
    this.changeGen = 0;
    this.readyGen = 0;
    this.countdownEnd = 0;
    this.baseCountdownEnd = 0;
    this.countdownTimer = null;
    this.heldForHost = false;   // the countdown ran out while the host was booting; F_START waits for it
    this.countdownMs = positiveMs(opts.countdownMs, READY_COUNTDOWN_MS);
    this.allReadyMs = positiveMs(opts.allReadyMs, READY_ALL_MS);
    this.helloTimeoutMs = positiveMs(opts.helloTimeoutMs, HELLO_TIMEOUT_MS);
    this._now = opts.now ?? (() => Date.now());
    this._setTimer = opts.setTimer ?? ((fn, ms) => setTimeout(fn, ms));
    this._clearTimer = opts.clearTimer ?? ((id) => clearTimeout(id));
    this.nextAddr = 1;     // round-robin 1..254: a freed address is not handed straight to the next joiner
    this.hadHost = false;  // a host joined since the room was last empty (guards the host's pending claim on empty)
    this.trackCal = TRACK_TO_CAL[opts.track] || 1;
    this.trackMode = 0;    // 0 = selected/voted, 1 = auto-rotated after race
    this.raceInProgress = false;
    this.recentNonces = new Map();  // nonce -> { addr, expiresAt } for IP preservation across transient WS drops
    this.hostBeacons = new Map();   // `${sport}:${dport}` -> { frame: Uint8Array, ts }
  }

  // Legacy (<65 byte) HELLOs carry no role: isHost stays null and counts as a host, as before the flag existed.
  get hasHost() { return this.members.some((m) => m.isHost !== false); }
  get hostReady() { return this.members.some((m) => m.isHost !== false && m.presence === PRESENCE_LOBBY); }
  get phase() {
    if (!this.hasHost) return "hostless";
    if (this.raceInProgress) return "racing";
    if (this.countdownEnd > 0) return "countdown";
    if (this.hostReady) return "lobby";
    return "booting";
  }
  get trackName() { return CAL_TO_TRACK[this.trackCal] || "bahrain"; }

  setTrack(trackOrCal) {
    const cal = typeof trackOrCal === "number" ? trackOrCal : TRACK_TO_CAL[String(trackOrCal || "").toLowerCase()] || 0;
    if (CAL_TO_TRACK[cal] && !this.hasHost) {
      this.trackCal = cal;
      this.trackMode = 0;
    }
  }

  maybeFinishRace() {
    if (!this.raceInProgress || this.members.length === 0) return false;
    if (this.hasHost) {
      if (this.members.some((m) => m.isHost !== false && m.presence === PRESENCE_RACING)) return false;
      if (!this.members.some((m) => m.isHost !== false && m.presence === PRESENCE_LOBBY)) return false;
    } else {
      if (this.members.some((m) => m.presence === PRESENCE_RACING)) return false;
      if (!this.members.some((m) => m.presence === PRESENCE_LOBBY)) return false;
    }
    this.raceInProgress = false;
    for (const m of this.members) m.ready = false;
    const anyVotes = this.members.some((m) => m.vote > 0);
    if (!anyVotes) {
      const idx = Math.max(0, CHILL_CAL_IDS.indexOf(this.trackCal));
      this.trackCal = CHILL_CAL_IDS[(idx + 1) % CHILL_CAL_IDS.length];
      this.trackMode = 1;
      this.log(`room: post-race auto-rotate -> ${this.trackName} (cal=${this.trackCal})`);
      this.broadcastTrack();
    }
    this.onChange?.();
    return true;
  }

  // A new transport connection: send(Uint8Array) writes one frame, close() drops the connection.
  connect(send, close, who) {
    const me = {
      send: (f) => {
        if (me.dead) return false;
        try {
          send(f);
          return true;
        } catch (err) {
          me.dead = true;
          this.log(`room: send failed for ${who}: ${err?.message || err}`);
          try { close?.(); } catch (cerr) { this.log(`room: close failed for ${who}: ${cerr?.message || cerr}`); }
          this.leave(me);
          return false;
        }
      },
      close,
      who,
      addr: 0,
      name: "",
      joined: false,
      dead: false,
      ready: false,
      presence: PRESENCE_LOBBY,
      presenceAt: 0,
      sigWindowStart: 0,
      sigCount: 0,
      packets: 0,
      nonce: 0n,
      isHost: null,
      capTrack: false,
      vote: 0,
      voteAt: 0,
      helloTimer: null,
    };
    // A socket that never completes HELLO is closed, so it cannot hold an /__admit claim or a slot forever.
    me.helloTimer = this._setTimer(() => {
      me.helloTimer = null;
      if (me.joined || me.dead) return;
      me.dead = true;
      this.log(`room: ${who} sent no HELLO within ${this.helloTimeoutMs} ms, closing`);
      try { close?.(); } catch (err) { this.log(`room: close failed for ${who}: ${err?.message || err}`); }
    }, this.helloTimeoutMs);
    me.helloTimer?.unref?.();
    return me;
  }

  // One frame from this connection (a whole WebSocket message). Returns false when the connection must close.
  message(me, data) {
    if (me.dead || data.length < 5 || new DataView(data.buffer, data.byteOffset).getUint32(0, true) !== data.length - 4) return false;
    const type = data[4], body = data.subarray(5), view = new DataView(body.buffer, body.byteOffset, body.length);
    if (!me.joined) return this.hello(me, type, body, view);
    if (type === F_READY && body.length >= 1) {
      me.ready = body[0] !== 0 && me.presence === PRESENCE_LOBBY;   // a booting/racing member is never lobby-ready
      this.reconcileReady();
      return !me.dead;
    }
    if (type === F_PRESENCE) {
      if (body.length !== 1 || body[0] > PRESENCE_RACING) return !me.dead;
      const prevPhase = this.phase, prevHostReady = this.hostReady;
      const prev = me.presence;
      me.presence = body[0];
      me.presenceAt = this._now();
      if (me.presence !== PRESENCE_LOBBY) me.ready = false;
      if (me.isHost !== false && me.presence !== PRESENCE_LOBBY) this.hostBeacons.clear();
      let finished = false;
      if (me.presence === PRESENCE_RACING) {
        this.raceInProgress = true;
        this.hostBeacons.clear();
        for (const m of this.members) { m.vote = 0; m.voteAt = 0; }
      } else if (me.presence === PRESENCE_LOBBY && (prev !== PRESENCE_LOBBY || this.raceInProgress)) {
        finished = this.maybeFinishRace();
      }
      const readyChanged = this.reconcileReady();
      if (!finished && !readyChanged && (this.phase !== prevPhase || this.hostReady !== prevHostReady)) this.onChange?.();
      return !me.dead;
    }
    if (type === F_VOTE && body.length === 1) {
      const cal = body[0];
      if (me.presence !== PRESENCE_RACING && (cal === 0 || CAL_TO_TRACK[cal])) {
        me.vote = cal;
        me.voteAt = cal ? this._now() : 0;
        this.resolveVotes(0);
      }
      return !me.dead;
    }
    if (type === F_ROLE && body.length === 1 && body[0] <= 1) {
      const nextHost = body[0] === 1;
      if (me.isHost !== nextHost) {
        me.isHost = nextHost;
        if (nextHost) this.hadHost = true;
        else this.hostBeacons.clear();
        this.log(`room: ${me.name} (${ipStr(me.addr)}) role -> ${nextHost ? "host" : "peer"} (hasHost=${this.hasHost})`);
        const finished = nextHost ? this.maybeFinishRace() : false;
        if (!finished) this.onChange?.();
        if (nextHost && this.members.some((m) => m.vote > 0)) this.resolveVotes(this.trackMode);
        this.reconcileReady();
      }
      return !me.dead;
    }
    if (type === F_PING) {
      if (body.length === 8) me.send(frame(F_PONG, body));
      return !me.dead;
    }
    if (type === F_SIGNAL) {
      this.signal(me, body, view);
      return !me.dead;
    }
    if (type !== F_PACKET || body.length < 9) return !me.dead;
    const dst = view.getUint32(4, true);
    me.packets++;
    const out = frame(F_PACKET, cat(u32(me.addr), body.subarray(4)));
    const isBcast = dst === BROADCAST || dst === (SUBNET | 255);
    const to = this.members.filter((m) => m !== me && (isBcast || m.addr === dst));
    if (!to.length && body[8] === K_SYN && body.length >= 13) {   // nobody there: refuse the connection
      if (!me.send(frame(F_PACKET, cat(u32(dst, me.addr), Uint8Array.of(K_SYNACK), body.subarray(9, 13), Uint8Array.of(0))))) return false;
    }
    for (const m of to) m.send(out);
    if (!me.dead && body[8] === K_DGRAM && body.length >= 13 && isBcast && !this.raceInProgress) {
      const nowMs = this._now();
      if (me.isHost) {
        const key = `${view.getUint16(9, true)}:${view.getUint16(11, true)}`;
        this.hostBeacons.delete(key);
        this.hostBeacons.set(key, { frame: new Uint8Array(out), ts: nowMs });
        while (this.hostBeacons.size > HOST_BEACON_MAX) {
          this.hostBeacons.delete(this.hostBeacons.keys().next().value);
        }
      } else if (this.hostBeacons.size > 0) {
        for (const [k, entry] of [...this.hostBeacons.entries()]) {
          if (nowMs - entry.ts >= HOST_BEACON_TTL_MS) {
            this.hostBeacons.delete(k);
          } else {
            if (!me.send(entry.frame)) break;
          }
        }
      }
    }
    return !me.dead;
  }

  // WebRTC signaling relay: only to the addressed member, with the sender's address stamped in; anything else drops.
  signal(me, body, view) {
    if (body.length < 5 || body.length > 5 + SIGNAL_MAX_PAYLOAD || body[4] < 1 || body[4] > 4) return;
    const now = this._now();
    if (now - me.sigWindowStart >= SIGNAL_WINDOW_MS) { me.sigWindowStart = now; me.sigCount = 0; }
    if (me.sigCount >= SIGNAL_MAX_PER_WINDOW) return;
    me.sigCount++;
    const dst = view.getUint32(0, true);
    if (dst === me.addr) return;
    const to = this.members.find((m) => m.addr === dst);
    if (to) to.send(frame(F_SIGNAL, cat(u32(me.addr), body.subarray(4))));
  }

  hello(me, type, body, view) {
    if (type !== F_HELLO || body.length < 56 || view.getUint32(0, true) !== ROOM_MAGIC) return false;
    const reject = (why) => { me.send(frame(F_REJECT, padded(why, 64))); return false; };
    if (view.getUint32(4, true) !== ROOM_VERSION) return reject("different f1ce version");
    if (this.password && cstr(body.subarray(24, 56)) !== this.password) return reject("wrong password");
    me.name = cstr(body.subarray(8, 24));
    if (body.length >= 64) me.nonce = view.getBigUint64(56, true);
    if (body.length >= 65) {
      me.isHost = (body[64] & 1) === 1;
      me.capTrack = (body[64] & 2) !== 0;
    }
    // Same tab reconnecting (same nonce): its old socket is a ghost; drop it before counting or addressing.
    const ghost = me.nonce !== 0n && this.members.find((m) => m.nonce === me.nonce);
    // Removed without its own broadcast: the join below sends the new list, so $rooms never sees a 1 -> 0 -> 1 flicker
    // (which would drop the room's seniority and could free the site for a racing claim).
    let ghostHadVote = false, ghostWasHost = false, ghostHadReady = false;
    if (ghost) {
      this.log(`room: ${me.name} reconnected, evicting ghost ${ipStr(ghost.addr)}`);
      ghostHadVote = ghost.vote > 0;
      ghostWasHost = ghost.isHost;
      ghostHadReady = ghost.ready || this.countdownEnd > 0;
      ghost.dead = true;
      this.members.splice(this.members.indexOf(ghost), 1);
      try { ghost.close?.(); } catch (err) { this.log(`room: close failed for ${ghost.who}: ${err?.message || err}`); }
    }
    if (this.members.length >= ROOM_MAX) return reject("room full");
    const used = new Set(this.members.map((m) => m.addr));
    const nowMs = this._now();
    // Preserve virtual LAN IP across transient WS reconnects for the same tab nonce (ONLINE.BIN caches cellNetCtl IP once at boot).
    if (me.nonce !== 0n) {
      const prevAddr = ghost ? ghost.addr : (this.recentNonces.get(me.nonce)?.expiresAt > nowMs ? this.recentNonces.get(me.nonce).addr : 0);
      this.recentNonces.delete(me.nonce);
      if (prevAddr && !used.has(prevAddr)) me.addr = prevAddr;
    }
    for (let i = 0; i < 254 && !me.addr; i++) {
      const a = ((this.nextAddr - 1 + i) % 254) + 1, addr = (SUBNET | a) >>> 0;
      if (!used.has(addr)) { me.addr = addr; this.nextAddr = (a % 254) + 1; }
    }
    if (!me.addr) return reject("room full");
    if (!me.send(frame(F_WELCOME, u32(me.addr)))) {
      if (ghost) {
        if (this.members.length === 0) this.raceInProgress = false;
        if (ghostWasHost || this.members.length === 0 || !this.hasHost) this.hostBeacons.clear();
        this.membersChanged();
        if (this.members.length > 0) this.maybeFinishRace();
        if (ghostHadVote && this.members.length > 0) this.resolveVotes(this.trackMode);
        if (ghostHadReady || this.members.some((m) => m.capTrack)) this.reconcileReady();
      }
      return false;
    }
    me.joined = true;
    me.presenceAt = this._now();
    if (me.helloTimer !== null) { this._clearTimer(me.helloTimer); me.helloTimer = null; }
    if (me.isHost !== false) this.hadHost = true;
    this.members.push(me);
    this.log(`room: ${me.name} joined as ${ipStr(me.addr)} from ${me.who} (${this.members.length} members)`);
    this.membersChanged();
    if (ghostHadVote) this.resolveVotes(this.trackMode);
    if (me.capTrack) {
      me.send(this.trackFrame());
      me.send(this.readyFrame());
    }
    if (this.countdownEnd > 0 || this.members.some((m) => m.ready)) this.reconcileReady();
    return !me.dead;
  }

  // The connection is gone (closed by either side). Safe to call more than once.
  leave(me) {
    if (me.helloTimer !== null) { this._clearTimer(me.helloTimer); me.helloTimer = null; }
    const at = this.members.indexOf(me);
    if (at < 0) return;
    const hadReady = me.ready || this.countdownEnd > 0;
    const hadVote = me.vote > 0;
    this.members.splice(at, 1);
    if (me.nonce !== 0n && me.addr) {
      const nowMs = this._now();
      this.recentNonces.set(me.nonce, { addr: me.addr, expiresAt: nowMs + 15_000 });
      if (this.recentNonces.size > 64) {
        for (const [k, v] of this.recentNonces) if (v.expiresAt <= nowMs) this.recentNonces.delete(k);
      }
    }
    if (this.members.length === 0) this.raceInProgress = false;
    if (me.isHost || this.members.length === 0 || !this.hasHost) this.hostBeacons.clear();
    this.log(`room: ${me.name} (${ipStr(me.addr)}) left after ${me.packets} packets (${this.members.length} members)`);
    this.membersChanged();
    if (this.members.length > 0) this.maybeFinishRace();
    if (hadVote && this.members.length > 0) this.resolveVotes(this.trackMode);
    if (hadReady || this.members.some((m) => m.capTrack)) this.reconcileReady();
  }

  trackFrame() {
    const voters = this.members.filter((m) => m.vote > 0);
    return frame(F_TRACK, cat(
      Uint8Array.of(this.trackCal, this.trackMode, voters.length),
      ...voters.map((m) => cat(u32(m.addr), Uint8Array.of(m.vote))),
    ));
  }

  broadcastTrack() {
    const f = this.trackFrame();
    for (const m of [...this.members]) {
      if (m.capTrack) m.send(f);
    }
  }

  resolveVotes(mode = 0) {
    const counts = new Map();
    const earliest = new Map();
    let hostVote = 0;
    for (const m of this.members) {
      if (!m.vote || !CAL_TO_TRACK[m.vote]) continue;
      counts.set(m.vote, (counts.get(m.vote) || 0) + 1);
      if (!earliest.has(m.vote) || m.voteAt < earliest.get(m.vote)) earliest.set(m.vote, m.voteAt);
      if (m.isHost !== false) hostVote = m.vote;
    }
    let best = this.trackCal;
    if (counts.size > 0) {
      let bestN = 0;
      for (const [cal, n] of counts.entries()) {
        if (n > bestN) { bestN = n; best = cal; }
        else if (n === bestN) {
          // Deterministic tie-break: host vote wins, else keep current track if tied, else earliest vote.
          if (cal === hostVote && best !== hostVote) best = cal;
          else if (best !== hostVote && cal === this.trackCal && best !== this.trackCal) best = cal;
          else if (best !== hostVote && best !== this.trackCal && (earliest.get(cal) || 0) < (earliest.get(best) || 0)) best = cal;
        }
      }
    }
    const changed = best !== this.trackCal || mode !== this.trackMode;
    this.trackCal = best;
    this.trackMode = mode;
    if (changed) {
      this.log(`room: track -> ${this.trackName} (cal=${this.trackCal}, mode=${this.trackMode})`);
      this.onChange?.();
    }
    this.broadcastTrack();
  }

  clearCountdown() {
    if (this.countdownTimer !== null) {
      this._clearTimer(this.countdownTimer);
      this.countdownTimer = null;
    }
    this.countdownEnd = 0;
    this.baseCountdownEnd = 0;
    this.heldForHost = false;
  }

  readyFrame(now = this._now()) {
    const rem = this.countdownEnd > now ? Math.max(0, Math.round(this.countdownEnd - now)) : 0;
    return frame(F_READY, cat(
      u32(rem, this.members.length),
      ...this.members.map((m) => cat(u32(m.addr), Uint8Array.of(m.ready ? 1 : 0))),
      Uint8Array.from(this.members, (m) => m.presence),   // trailing: old clients stop at 8 + 5n
    ));
  }

  // Ready state from presence: only lobby members count toward ready; a member booting for < BOOT_CAP_MS keeps the
  // countdown from going fast, and a booting host holds F_START until it reaches the lobby (or its boot cap ends).
  // Never start a race when the room has no host or while anyone is still racing/loading/on results (PRESENCE_RACING).
  readyState(now = this._now()) {
    const lobby = this.members.filter((m) => m.presence === PRESENCE_LOBBY);
    const booting = (m) => m.presence === PRESENCE_BOOTING && now - m.presenceAt < BOOT_CAP_MS;
    const anyRacing = this.members.some((m) => m.presence === PRESENCE_RACING);
    const readyCount = lobby.reduce((acc, m) => acc + (m.ready ? 1 : 0), 0);
    const hostBootEnd = this.members.reduce((end, m) => (m.isHost === true && booting(m) ? Math.max(end, m.presenceAt + BOOT_CAP_MS) : end), 0);
    return {
      active: this.hasHost && !anyRacing && this.members.length >= 2 && readyCount > 0,
      allReady: this.hasHost && !anyRacing && lobby.length >= 1 && readyCount === lobby.length && !this.members.some(booting),
      hostBootEnd,
    };
  }

  armCountdown(now = this._now()) {
    if (this.countdownTimer !== null) this._clearTimer(this.countdownTimer);
    const delay = Math.max(10, this.countdownEnd - now);
    this.countdownTimer = this._setTimer(() => this.fireStart(), delay);
    this.countdownTimer?.unref?.();
  }

  broadcastReady(gen, now = this._now()) {
    const f = this.readyFrame(now);
    for (const m of [...this.members]) {
      m.send(f);
      if (this.readyGen !== gen) return false;
    }
    return true;
  }

  reconcileReady() {
    const prevPhase = this.phase, prevHostReady = this.hostReady;
    const gen = ++this.readyGen;
    const now = this._now();
    const { active, allReady, hostBootEnd } = this.readyState(now);
    if (active) {
      if (this.heldForHost && hostBootEnd <= now) {   // the held host arrived: the countdown starts over
        this.heldForHost = false;
        this.countdownEnd = 0;
        this.baseCountdownEnd = 0;
      }
      if (!this.countdownEnd) {
        this.baseCountdownEnd = now + this.countdownMs;
        this.countdownEnd = now + (allReady ? this.allReadyMs : this.countdownMs);
      } else if (allReady && this.countdownEnd - now > this.allReadyMs) {
        this.countdownEnd = now + this.allReadyMs;
      } else if (!allReady && this.countdownEnd < this.baseCountdownEnd) {
        // Restore the remaining original countdown deadline instead of resetting to a fresh 30s (blocks ready-spam stall).
        this.countdownEnd = this.baseCountdownEnd;
      }
      this.armCountdown(now);
    } else {
      this.clearCountdown();
    }
    this.broadcastReady(gen, now);
    const changed = this.phase !== prevPhase || this.hostReady !== prevHostReady;
    if (changed) this.onChange?.();
    return changed;
  }

  fireStart() {
    const prevPhase = this.phase, prevHostReady = this.hostReady;
    const gen = ++this.readyGen;
    const now = this._now();
    this.clearCountdown();
    const n = this.members.length;
    const { active, hostBootEnd } = this.readyState(now);
    if (active && hostBootEnd > now) {   // host still booting: hold until it reaches the lobby or its boot cap ends
      this.countdownEnd = hostBootEnd;
      this.heldForHost = true;
      this.armCountdown(now);
      this.broadcastReady(gen, now);
      if (this.phase !== prevPhase || this.hostReady !== prevHostReady) this.onChange?.();
      return;
    }
    if (!active) {
      this.broadcastReady(gen, now);
      if (this.phase !== prevPhase || this.hostReady !== prevHostReady) this.onChange?.();
      return;
    }
    for (const m of this.members) { m.ready = false; m.vote = 0; m.voteAt = 0; }
    const startF = frame(F_START);
    const readyF = this.readyFrame(now);
    this.log(`room: ready countdown finished (${n} members) -> F_START`);
    for (const m of [...this.members]) {
      m.send(startF);
      if (this.readyGen !== gen) return;
      m.send(readyF);
      if (this.readyGen !== gen) return;
    }
    if (this.phase !== prevPhase || this.hostReady !== prevHostReady) this.onChange?.();
  }

  membersChanged() {
    const gen = ++this.changeGen;
    const list = frame(F_MEMBERS, cat(u32(this.members.length),
      ...this.members.map((m) => cat(u32(m.addr), padded(m.name, 16)))));
    for (const m of [...this.members]) {
      m.send(list);
      if (this.changeGen !== gen) return;
    }
    this.onChange?.(this.members);
    if (!this.members.length) this.hadHost = false;
  }
}
