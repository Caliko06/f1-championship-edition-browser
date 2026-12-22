// Free Practice ghost relay, transport-agnostic: broadcasts player poses (token bucket: 30 burst, 25/s sustained, so a
// jittery 20 Hz sender never loses a pose) and cycles through the 8 chill
// circuits on a rotation clock while at least one real player is connected.

export const CHILL_TRACKS = [
  "bahrain",
  "silverstone",
  "monaco",
  "monza",
  "suzuka",
  "brazil",
  "canada",
  "melbourne",
];

export const DEFAULT_ROTATION_MS = 10 * 60 * 1000;
export const POSE_BURST = 30, POSE_RATE_PER_SEC = 25, POSE_CACHE_TTL_MS = 5_000, PRACTICE_MAX = 16, POSE_MAX_BYTES = 2048;

const dec = new TextDecoder();
const sanitizeName = (s) => (typeof s === "string" ? s.trim().slice(0, 32) : "");

export class PracticeCore {
  constructor({
    tracks = CHILL_TRACKS,
    durationMs = DEFAULT_ROTATION_MS,
    poseBurst = POSE_BURST,
    poseRatePerSec = POSE_RATE_PER_SEC,
    now = () => Date.now(),
    setTimer = (fn, ms) => setTimeout(fn, ms),
    clearTimer = (id) => clearTimeout(id),
    onChange = null,
    log = (msg) => console.warn(msg),
  } = {}) {
    this.tracks = Array.isArray(tracks) && tracks.length ? tracks.map(String) : [...CHILL_TRACKS];
    this.durationMs = Number.isFinite(durationMs) && durationMs > 0 ? durationMs : DEFAULT_ROTATION_MS;
    this.poseBurst = poseBurst;
    this.poseRatePerSec = poseRatePerSec;
    this.now = now;
    this.setTimer = setTimer;
    this.clearTimer = clearTimer;
    this.onChange = onChange;
    this.log = log;
    this.trackIndex = 0;
    this.endsAt = null;
    this.timer = null;
    this.nextId = 1;
    this.players = new Map();
  }

  get track() {
    return this.tracks[this.trackIndex];
  }

  configure({ tracks, durationMs, track } = {}) {
    if (Array.isArray(tracks) && tracks.length) {
      this.tracks = tracks.map(String);
      this.trackIndex %= this.tracks.length;
      if (this.tracks.length <= 1) this.stopClock();
    }
    if (Number.isFinite(durationMs) && durationMs > 0) {
      this.durationMs = durationMs;
    }
    if (typeof track === "string" && track) {
      const idx = this.tracks.indexOf(track);
      if (idx >= 0) this.trackIndex = idx;
    } else if (Number.isInteger(track) && track >= 0 && track < this.tracks.length) {
      this.trackIndex = track;
    }
  }

  playerList() {
    return [...this.players.values()].map((p) => ({ id: p.id, name: p.name, lap: p.lap }));
  }

  sessionPayload(extra = {}) {
    return {
      type: "session",
      ...extra,
      track: this.track,
      trackIndex: this.trackIndex,
      endsAt: this.endsAt,
      players: this.playerList(),
    };
  }

  info() {
    return {
      online: this.players.size,
      track: this.track,
      endsAt: this.endsAt,
      players: this.playerList(),
    };
  }

  startClock() {
    if (this.tracks.length <= 1) {
      this.stopClock();
      return;
    }
    if (this.timer !== null) {
      this.clearTimer(this.timer);
      this.timer = null;
    }
    this.endsAt = this.now() + this.durationMs;
    this.timer = this.setTimer(() => {
      this.timer = null;
      this.rotate();
    }, this.durationMs);
    this.timer?.unref?.();
  }

  stopClock() {
    if (this.timer !== null) {
      this.clearTimer(this.timer);
      this.timer = null;
    }
    this.endsAt = null;
  }

  connect(send, close, { name = "" } = {}) {
    if (this.players.size >= PRACTICE_MAX) {
      try { close?.(); } catch (cerr) { this.log(`[practice] close failed for full room: ${cerr?.message || cerr}`); }
      return { id: "", name: "", lap: 0, dead: true, send: () => false, close };
    }
    const id = String(this.nextId++);
    const me = {
      id,
      name: sanitizeName(name),
      lap: 0,
      dead: false,
      send: (msg) => {
        if (me.dead) return false;
        try {
          send(msg);
          return true;
        } catch (err) {
          me.dead = true;
          this.log(`[practice] send failed for ${id}: ${err?.message || err}`);
          try { close?.(); } catch (cerr) { this.log(`[practice] close failed for ${id}: ${cerr?.message || cerr}`); }
          this.leave(me);
          return false;
        }
      },
      close,
      poseTokens: this.poseBurst,
      poseTokensAt: this.now(),
      lastPose: null,
      lastPoseAt: 0,
    };
    this.players.set(id, me);
    if (this.players.size === 1) this.startClock();
    if (me.send(JSON.stringify(this.sessionPayload({ id })))) {
      const now = this.now();
      for (const p of [...this.players.values()]) {
        if (p !== me && p.lastPose && now - p.lastPoseAt < POSE_CACHE_TTL_MS) {
          if (!me.send(p.lastPose)) break;
        }
      }
      if (!me.dead) this.onChange?.();
    }
    return me;
  }

  message(me, raw) {
    if (me.dead || !this.players.has(me.id)) return false;
    const rawLen = typeof raw === "string" ? raw.length : (raw?.byteLength ?? 0);
    if (rawLen > POSE_MAX_BYTES) return true;
    const now = this.now();
    me.poseTokens = Math.min(this.poseBurst, me.poseTokens + ((now - me.poseTokensAt) * this.poseRatePerSec) / 1000);
    me.poseTokensAt = now;
    if (me.poseTokens < 1) return true;
    me.poseTokens -= 1;

    let text = raw;
    if (typeof text !== "string") {
      if (text instanceof ArrayBuffer || ArrayBuffer.isView(text)) text = dec.decode(text);
      else return true;
    }
    let msg;
    try { msg = JSON.parse(text); } catch { return true; }
    if (!msg || typeof msg !== "object" || msg.type !== "pose") return true;

    if (!Number.isFinite(msg.x) || !Number.isFinite(msg.y) || !Number.isFinite(msg.z)) return true;
    const yaw = Number.isFinite(msg.yaw) ? msg.yaw : 0;
    const speed = Number.isFinite(msg.speed) ? msg.speed : 0;
    if (Number.isInteger(msg.lap) && msg.lap >= 0) me.lap = msg.lap;
    const clean = sanitizeName(msg.name);
    if (clean) me.name = clean;

    const pose = { type: "pose", id: me.id, x: msg.x, y: msg.y, z: msg.z, yaw, speed, lap: me.lap, name: me.name };
    // Optional, relayed only when valid: sender clock (ms), sequence number, pitch and roll.
    if (Number.isFinite(msg.t)) pose.t = msg.t;
    if (Number.isInteger(msg.seq) && msg.seq >= 0) pose.seq = msg.seq;
    if (Number.isFinite(msg.pitch)) pose.pitch = msg.pitch;
    if (Number.isFinite(msg.roll)) pose.roll = msg.roll;
    const out = JSON.stringify(pose);
    me.lastPose = out;
    me.lastPoseAt = now;
    for (const p of [...this.players.values()]) {
      if (p !== me) p.send(out);
    }
    return !me.dead;
  }

  rotate() {
    if (this.players.size === 0) {
      this.stopClock();
      return;
    }
    this.trackIndex = (this.trackIndex + 1) % this.tracks.length;
    for (const p of this.players.values()) {
      p.lap = 0;
      p.lastPose = null;
      p.lastPoseAt = 0;
    }
    this.startClock();
    const before = this.players.size;
    const out = JSON.stringify(this.sessionPayload());
    for (const p of [...this.players.values()]) p.send(out);
    if (this.players.size > 0 && this.players.size === before) this.onChange?.();
  }

  leave(me) {
    if (!this.players.delete(me.id)) return;
    if (this.players.size === 0) this.stopClock();
    if (this.players.size > 0) {
      const out = JSON.stringify({ type: "leave", id: me.id, name: me.name || "" });
      for (const p of [...this.players.values()]) p.send(out);
    }
    this.onChange?.();
  }
}
