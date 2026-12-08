#!/usr/bin/env python3
"""Explain lag spikes from a browser [perf] telemetry log.

Usage: python3 tools/perf_report.py <telemetry.log> [--shots DIR]
"""

import base64, os, re, sys
from collections import Counter

KV_RE = re.compile(r'([A-Za-z_]\w*)=("[^"]*"|\S+)')
NUM_RE = re.compile(r'-?\d+(?:\.\d+)?')
STALL_MIN_MS, SUSPECT_RATIO, BLACK_LUMA = 100.0, 0.5, 8


def to_num(text, default=None):
    m = NUM_RE.search(str(text)) if text is not None else None
    return float(m.group(0)) if m else default


def split_nums(text, n):
    parts = (text or '').split('/')
    return tuple(to_num(parts[i]) if i < len(parts) and parts[i] else None for i in range(n))


def kv_of(text):
    return {m.group(1): m.group(2).strip('"') for m in KV_RE.finditer(text)}


def new_session(t0=None):
    return {'query': '(no start line)', 'gpu': None, 'cores': None, 't0': t0,
            'samples': [], 'stalls': [], 'syncfs': [], 'events': [], 'g': []}


def parse(path):
    sessions, cur = [], None
    with open(path, 'r', encoding='utf-8', errors='replace') as fh:
        for raw in fh:
            line = raw.strip()
            if not line.startswith('[perf]'):
                continue
            body = line[6:].strip()
            if not body:
                continue
            tokens = body.split()
            head, kv = tokens[0], kv_of(body)
            if head == 'start':
                s = new_session(to_num(kv.get('t0')))
                s['iso'] = tokens[1] if len(tokens) > 1 else '-'
                s['query'] = tokens[2] if len(tokens) > 2 else '-'
                s['cores'] = to_num(kv.get('cores'))
                if (gm := re.search(r'\bgpu=(.*)$', body)):
                    s['gpu'] = re.sub(r'\s+[A-Za-z_]\w*=.*$', '', gm.group(1)).strip() or None
                sessions.append(s)
                cur = s
                continue
            if cur is None:
                cur = new_session()
                sessions.append(cur)
            if head in ('stall', 'syncfs'):
                m = re.search(rf'{head}\s+(\S+)', body)
                cur['stalls' if head == 'stall' else 'syncfs'].append(
                    {'ms': to_num(m.group(1)) if m else None, 't': to_num(kv.get('t'))})
            elif head == 'event':
                name = re.sub(r'\s+t=\S+.*$', '', body[5:]).strip()
                cur['events'].append({'name': name, 't': to_num(kv.get('t'))})
            elif head == 'g':
                ts = to_num(kv.get('ts'))
                t = (ts - cur['t0']) / 1000.0 if (cur['t0'] is not None and ts is not None) else None
                dn, dt, dm = split_nums(kv.get('disc'), 3)
                tn, tt, tm = split_nums(kv.get('tex'), 3)
                cur['g'].append({
                    't': t, 'disc_n': dn, 'disc_total': dt, 'disc_max': dm,
                    'tex_n': tn, 'tex_total': tt, 'tex_max': tm,
                    **{k: to_num(kv.get(k)) for k in ('fl', 'frame', 'lockw', 'kb', 'prog', 'draws', 'lost', 'heap', 'texlive')},
                })
            elif (t := to_num(kv.get('t'))) is not None:
                ln, lm = split_nums(kv.get('long'), 2)
                cur['samples'].append({
                    't': t, 'long_n': ln, 'long_max': lm, 'vis': kv.get('vis'),
                    **{k: to_num(kv.get(k)) for k in ('fps', 'worst', 'luma', 'logs', 'heap', 'under')},
                })
    return sessions


fmt = lambda v, spec='%.1f': '-' if v is None else (spec % v)


def render_table(rows, left_cols):
    widths = [max(len(str(r[i])) for r in rows) for i in range(len(rows[0]))]
    return '\n'.join(
        '  '.join(str(c).ljust(widths[i]) if i in left_cols else str(c).rjust(widths[i]) for i, c in enumerate(r)).rstrip()
        for r in rows
    )


def stall_map(session):
    found = {
        int(s['t']): {'t': s['t'], 'ms': s['worst'], 'source': 'worst'}
        for s in session['samples'] if s['worst'] is not None and s['worst'] >= STALL_MIN_MS
    }
    for st in session['stalls']:
        if st['t'] is None or st['ms'] is None:
            continue
        sec = int(st['t'])
        cur = found.get(sec)
        if cur is None:
            found[sec] = {'t': st['t'], 'ms': st['ms'], 'source': 'stall'}
        else:
            if st['ms'] > cur['ms']:
                cur['ms'], cur['t'] = st['ms'], st['t']
            cur['source'] = 'both'
    return dict(sorted(found.items()))


def max_in(items, key):
    vals = [x[key] for x in items if x[key] is not None]
    return max(vals) if vals else None


def candidates(session, stall_t, second):
    win = lambda items: [x for x in items if x['t'] is not None and second - 1 <= int(x['t']) <= second]
    gs, samples = win(session['g']), win(session['samples'])
    syncs = [s['ms'] for s in session['syncfs'] if s['t'] is not None and s['ms'] is not None and abs(s['t'] - stall_t) <= 1.0]
    nearest = min(samples, key=lambda s: abs(s['t'] - stall_t)) if samples else None
    return {
        'disc': max_in(gs, 'disc_max'), 'lockw': max_in(gs, 'lockw'), 'tex': max_in(gs, 'tex_max'),
        'prog': max_in(gs, 'prog'), 'long': max_in(samples, 'long_max'),
        'syncfs': max(syncs) if syncs else None, 'logs': max_in(samples, 'logs'),
        'vis': nearest['vis'] if nearest else None,
    }


def pick_suspect(cand, stall_ms):
    scored = [(k, cand[k]) for k in ('disc', 'lockw', 'tex', 'long', 'syncfs') if cand[k] is not None]
    if not scored:
        return 'none'
    name, val = max(scored, key=lambda kv: kv[1])
    return name if val >= SUSPECT_RATIO * stall_ms else 'none'


def g_before(session, t):
    elig = [g for g in session['g'] if g['t'] is not None and g['t'] <= t + 1e-6]
    return max(elig, key=lambda g: g['t']) if elig else None


def runs_where(samples, pred, min_len=3, min_span=2.0):
    runs, run = [], []
    for s in sorted((x for x in samples if x['t'] is not None), key=lambda x: x['t']):
        if pred(s):
            if run and s['t'] - run[-1]['t'] > 2.0:
                runs.append(run)
                run = []
            run.append(s)
        elif run:
            runs.append(run)
            run = []
    if run:
        runs.append(run)
    return [r for r in runs if len(r) >= min_len and r[-1]['t'] - r[0]['t'] >= min_span]


def print_context(session, t_flag, label):
    print(f'  first: {label} at t={t_flag:.2f} s')
    rows = [['t', 'fps', 'luma', 'heap', 'texlive', 'lost']]
    for s in session['samples']:
        if s['t'] is not None and t_flag - 10 <= s['t'] < t_flag:
            g = g_before(session, s['t'])
            rows.append([
                fmt(s['t'], '%.2f'), fmt(s['fps'], '%.0f'), fmt(s['luma'], '%.0f'), fmt(s['heap'], '%.0f'),
                fmt(g['texlive'] if g else None, '%.0f'), fmt(g['lost'] if g else None, '%.0f'),
            ])
    if len(rows) == 1:
        print('     (no t-lines in the 10 s before)')
    else:
        print('\n'.join('     ' + l for l in render_table(rows, {0}).splitlines()))


def report_session(session, index, total):
    if session['t0'] is None and not (session['samples'] or session['stalls'] or session['syncfs']):
        print(f"== session {index} of {total}: {len(session['g'])} untimed g line(s) before the first start, ignored\n")
        return
    print(f"== session {index} of {total}: {session['query']}")
    hdr = ([f"gpu: {session['gpu']}"] if session['gpu'] else []) + ([f"cores: {fmt(session['cores'], '%.0f')}"] if session['cores'] else [])
    if hdr:
        print(' | '.join(hdr))
    times = [x['t'] for k in ('samples', 'stalls', 'syncfs', 'g') for x in session[k] if x['t'] is not None]
    fps_vals = [s['fps'] for s in session['samples'] if s['fps'] is not None]
    stalls = stall_map(session)
    big = sum(1 for st in stalls.values() if st['ms'] >= STALL_MIN_MS)
    print(f"duration: {fmt(max(times) if times else None)} s | mean fps: {fmt(sum(fps_vals) / len(fps_vals) if fps_vals else None)} | stalls >= {int(STALL_MIN_MS)} ms: {big}")

    if not stalls:
        print('stalls: none')
    else:
        rows = [['t', 'worst', 'disc', 'lockw', 'tex', 'prog', 'long', 'sync', 'logs', 'vis', 'suspect']]
        totals = Counter()
        for sec, st in stalls.items():
            c = candidates(session, st['t'], sec)
            suspect = pick_suspect(c, st['ms'])
            totals[suspect] += 1
            rows.append([
                fmt(st['t'], '%.2f'), fmt(st['ms'], '%.0f'),
                *(fmt(c[k], '%.0f') for k in ('disc', 'lockw', 'tex', 'prog', 'long', 'syncfs', 'logs')),
                c['vis'] or '-', suspect,
            ])
        print('\n' + render_table(rows, {0, 10}) + '\n')
        print('suspect totals: ' + (', '.join(f'{k}: {v}' for k, v in totals.most_common()) or 'none'))

    print('\nblack screen check:')
    findings = []
    if (br := runs_where(session['samples'], lambda s: s['luma'] is not None and s['luma'] < BLACK_LUMA and (s['fps'] or 0) > 0)):
        findings.append((br[0][0]['t'], 'black frames, renderer'))
    if (nf := runs_where(session['samples'], lambda s: s['fps'] is not None and s['fps'] == 0)):
        findings.append((nf[0][0]['t'], 'no frames'))
    if (lost := next((g for g in sorted((x for x in session['g'] if x['t'] is not None), key=lambda g: g['t']) if g['lost'] == 1), None)):
        findings.append((lost['t'], 'context lost'))
    if not findings:
        print('  clean: no black frames, no frame gap, no context loss')
    else:
        for t_flag, label in sorted(findings):
            print_context(session, t_flag, label)
    print('')


def save_shots(path, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    n = 0
    with open(path, errors='replace') as fh:
        for line in fh:
            if line.startswith('[perf] shot t='):
                parts = line.split()
                with open(os.path.join(out_dir, f'shot_{float(parts[2][2:]):07.1f}.jpg'), 'wb') as out:
                    out.write(base64.b64decode(parts[3].split(',', 1)[1]))
                n += 1
    print(f'{n} pictures in {out_dir}')


def main(argv):
    if len(argv) == 4 and argv[2] == '--shots':
        save_shots(argv[1], argv[3])
        argv = argv[:2]
    if len(argv) != 2:
        sys.stderr.write('usage: python3 tools/perf_report.py <telemetry.log> [--shots DIR]\n')
        return 2
    try:
        sessions = parse(argv[1])
    except OSError as err:
        sys.stderr.write(f'cannot read {argv[1]}: {err}\n')
        return 2
    if not sessions:
        print(f'no [perf] lines found in {argv[1]}')
        return 1
    for i, s in enumerate(sessions, 1):
        report_session(s, i, len(sessions))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
