"""Structure layouts out of a stock 5.15 module's type data (.BTF section, dumped with llvm-objcopy), without the exact kernel it was built
for. Numbers that belong to the missing kernel are worked out from the data itself. usage: read-btf.py module.btf name [name...] | --enums word"""
import struct, sys, collections
b = open(sys.argv[1], 'rb').read()
hl, to, tl, so, sl = struct.unpack_from('<5I', b, 4)
S = b[hl+so:hl+so+sl]; p = hl+to; end = p+tl; T = []
while p < end:
    n, i, s = struct.unpack_from('<3I', b, p); p += 12; k = i >> 24 & 31; v = i & 0xffff; f = i >> 31; x = []
    sz = {1: 4, 3: 12, 4: 12*v, 5: 12*v, 6: 8*v, 13: 8*v, 14: 4, 15: 12*v, 17: 4, 19: 12*v}.get(k, 0)
    if k in (4, 5, 6, 13, 3, 15, 19): x = list(struct.iter_unpack('<3I' if k in (4, 5, 3, 15, 19) else '<2I', b[p:p+sz]))
    p += sz; T.append((n, k, f, s, x))
names = {t[0] for t in T if t[0]}
# string base: every name of ours must start right after a zero byte; names below it belong to the kernel
starts = {0} | {i+1 for i, c in enumerate(S[:-1]) if c == 0}
hi = max(max((m[0] for t in T if t[1] in (4, 5) for m in t[4]), default=0), max(names))
best = max(range(hi-len(S)+1, hi+1), key=lambda d: sum((n-d) in starts for n in names if n >= d) - 3*sum((n-d) not in starts for n in names if n >= d))
def nm(o): return S[o-best:S.index(0, o-best)].decode() if o >= best else ('' if not o else '~%d' % o)
# id base: every function must point at a function prototype
fn = [t[3] for t in T if t[1] == 12]; pr = [i for i, t in enumerate(T) if t[1] == 13]
c = collections.Counter(f-i for f in fn[:40] for i in pr); base = max(c, key=lambda d: sum(0 <= f-d < len(T) and T[f-d][1] == 13 for f in fn))
good = sum(0 <= f-base < len(T) and T[f-base][1] == 13 for f in fn)
print('# %d types, functions that match a prototype: %d of %d' % (len(T), good, len(fn)))
def ty(i, d=0):
    if i < base or d > 8: return 'kernel#%d' % i, None
    n, k, f, s, x = T[i-base]
    if k in (4, 5): return ('union ' if k == 5 else 'struct ') + (nm(n) or '{}'), s
    if k == 2: return ty(s, d+1)[0] + '*', 8
    if k == 3: a = ty(x[0][0], d+1); return '%s[%d]' % (a[0], x[0][2]), a[1] and a[1]*x[0][2]
    if k == 8: a = ty(s, d+1); return nm(n), a[1]
    if k in (6, 19): return 'enum ' + nm(n), 4
    if k == 1: return nm(n), s
    return ty(s, d+1)
def show(i, off=0, ind=1):
    n, k, f, s, x = T[i]
    for a, t, o in x:
        o = (o & 0xffffff if f else o)//8; q = ty(t)
        print('%s%5d  %-30s %s' % ('  '*ind, off+o, nm(a) or '-', q[0]))
        if q[0].endswith('{}') and t >= base: show(t-base, off+o, ind+1)
if sys.argv[2] == '--enums':
    for n, k, f, s, x in T:
        if k == 6 and any(sys.argv[3].lower() in nm(a).lower() for a, _ in x): print(nm(n) or 'enum', ' '.join('%s=%#x' % (nm(a), v) for a, v in x))
else:
    for w in sys.argv[2:]:
        for i, t in enumerate(T):
            if t[1] in (4, 5) and nm(t[0]) == w: print('%s size %d' % (w, t[3])); show(i); break
        else: print(w, 'NOT HERE')
