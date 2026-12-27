#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""On the tablet as root: the official conformance streams through the decoder, frames compared by the md5 sums that come with them.
conformance.py FLUSTER_DIR HW_TEST DEVICE [-j N] [SUITE | SUITE:NAME]...
Get the streams first: fluster.py download JVT-AVC_V1 JVT-FR-EXT JCT-VC-HEVC_V1 VP9-TEST-VECTORS (github.com/fluendo/fluster).
Streams of a kind the chip does not have (extended profile, 4:2:2, 4:4:4, 10 bit) must end without "OK".
WRONG: other pictures than expected, and no error. ERROR: it ended with an error, so a player can go on in software. HANGS: no end within the time limit."""
import concurrent.futures, glob, json, os, re, subprocess, sys, tempfile

SUITES = {'JVT-AVC_V1': 'h264', 'JVT-FR-EXT': 'h264', 'JCT-VC-HEVC_V1': 'hevc', 'VP9-TEST-VECTORS': 'vp9'}
args = sys.argv[1:]
jobs = 3
if '-j' in args:
    i = args.index('-j'); jobs = int(args[i + 1]); del args[i:i + 2]
root, tool, dev, *want = args
if not want: want = list(SUITES)

def pieces(path, codec):
    """one access unit for each buffer; both fields of a frame together"""
    if os.path.exists(path + '.idx'): return ''
    out = subprocess.run(['ffprobe', '-v', 'quiet', '-f', codec, '-show_entries', 'packet=size', '-of', 'csv=p=0', path], capture_output=True, text=True).stdout
    sizes = [int(x) for x in re.findall(r'^\d+', out, re.M)]
    if sum(sizes) != os.path.getsize(path): return f'cut to {sum(sizes)} of {os.path.getsize(path)} bytes'
    with open(path + '.idx', 'w') as f: f.write('\n'.join(map(str, sizes)))
    return ''

def run(job):
    suite, v = job; codec = SUITES[suite]; path = os.path.join(root, 'resources', suite, v['name'], v['input_file'])
    if not os.path.exists(path):
        found = glob.glob(os.path.join(root, 'resources', suite, v['name'], '**', os.path.basename(v['input_file'])), recursive=True)
        if not found: return 'MISSING', suite, v['name'], ''
        path = found[0]
    if codec == 'vp9':
        if not path.endswith('.ivf'):
            if not os.path.exists(path + '.ivf'): subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', '-y', '-i', path, '-c', 'copy', path + '.ivf'])
            path += '.ivf'
        note = ''
    else: note = pieces(path, codec)
    if note: return 'CUT', suite, v['name'], note
    known = v['output_format'] in ('yuv420p', 'gray') and v.get('profile') != 'Extended'
    with tempfile.TemporaryDirectory(dir='/dev/shm') as d:
        fifo = d + '/f'; os.mkfifo(fifo)
        md = subprocess.Popen(['md5sum', fifo], stdout=subprocess.PIPE, text=True)
        try: p = subprocess.run([tool, dev, codec, path], capture_output=True, text=True, timeout=100, env=dict(os.environ, HW_DUMP=fifo, HW_I420='1', HW_SECS='90')); last = (p.stdout.strip().split('\n') or [''])[-1]
        except subprocess.TimeoutExpired: p = None; last = 'HANGS'
        try: got = md.communicate(timeout=5)[0][:32]
        except subprocess.TimeoutExpired: md.kill(); got = ''
    sig = -p.returncode if p and p.returncode < 0 else 0
    if sig: return 'ERROR', suite, v['name'], f"{v.get('profile') or ('' if known else v['output_format'])}: signal {sig}" + (f' ({last})' if last else '')
    good = last.startswith('OK') and got == v['result'].lower()
    bad = 'WRONG' if last.startswith('OK') else 'HANGS' if last == 'HANGS' or float((re.findall(r'([\d.]+) s$', last) or [0])[0]) >= 90 else 'ERROR'
    if known: return 'PASS' if good else bad, suite, v['name'], f"{v.get('profile') or ''}: {last}" + ('' if good or not last.startswith('OK') else ', wrong md5')
    if good: return 'EXTRA', suite, v['name'], f"{v.get('profile') or v['output_format']}: right although not expected"
    return (bad if bad != 'ERROR' else 'REFUSED'), suite, v['name'], f"{v.get('profile') or v['output_format']}: {last}"

todo = []
for w in want:
    s, _, n = w.partition(':')
    f = glob.glob(os.path.join(root, 'test_suites', '*', s + '.json'))[0]
    todo += [(s, v) for v in json.load(open(f))['test_vectors'] if not n or n == v['name']]
count = {}
with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
    for r, s, n, note in pool.map(run, todo):
        count[s, r] = count.get((s, r), 0) + 1
        if r not in ('PASS', 'REFUSED') or len(todo) < 9: print(r, s, n, note, flush=True)
for (s, r), n in sorted(count.items()): print(f'== {s}: {n} {r}')
sys.exit(any(r in ('WRONG', 'ERROR', 'HANGS', 'MISSING', 'CUT') for _, r in count))
