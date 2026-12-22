"""Builds the SPU recompiler tests. usage: gen_tests.py <EBOOT.elf|--synthetic-only> <output dir> [--break NAME]

Writes two synthetic programs (recompiled through the normal path), semantics.bin (hand-derived and
random vectors, expected values from cases.py and model.py) and diff.bin (functions of the real programs
run in the reference model). --break NAME flips one bit in the hand-derived expectation for NAME."""
import os, random, struct, sys, zlib, time
here = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [here, os.path.join(here, '..')]
from cases import C, words
from model import *
import programs, spurecomp
spurecomp.FLOW = False                                                 # the tests enter functions anywhere and compare all 128 registers; regflow.py is checked by --poison builds in the game

OPC = {}
for T, sh in ((T11, 21), (T10, 22), (T9, 23), (T8, 24), (T7, 25), (T4, 28)):
    for op, (n, f) in T.items(): OPC[n] = (op << sh, f)

def enc(n, rt=0, ra=0, rb=0, rc=0, imm=0):
    op, f = OPC[n]
    if f == 'rrr': return op | rt << 21 | rb << 14 | ra << 7 | rc
    if f == 'rr': return op | (imm & 0x3fff if n == 'stop' else rb << 14 | ra << 7 | rt)
    if f == 'ri7': return op | (imm & 127) << 14 | ra << 7 | rt
    if f == 'ri8': return op | (imm & 255) << 14 | ra << 7 | rt
    if f == 'ri10': return op | (imm & 1023) << 14 | ra << 7 | rt
    if f == 'ri16': return op | (imm & 0xffff) << 7 | rt
    if f == 'ri18': return op | (imm & 0x3ffff) << 7 | rt

def program(name, base, image, roots, text_end, pic=False):
    p = programs.Program()
    p.name, p.kind, p.base, p.image, p.pic = name, 'elf', base, bytes(image), pic
    p.entry, p.roots, p.text, p.mem_size = roots[0], list(roots), [(base, text_end)], len(image)
    p.guid, p.hash = name.encode().ljust(16, b'\0')[:16], ''
    return p

# ---------------------------------------------------------------- one instruction per function
def imms(n, f):
    if f == 'ri7': return [0, 1, 7, 8, 15, 16, 31, 32, 63, 64, 127, 85]
    if f == 'ri8': return [155 - s for s in (0, 1, 16, 31, 64, 65, 127)] if n[-1] == 't' and n[0:2] in ('cs', 'cu') else [173 - s for s in (0, 1, 16, 31, 127)]
    if f == 'ri10': return [0, 1, -1, 511, -512, 127, -128, 255]
    if f == 'ri16': return [0, 1, 0x7fff, 0x8000, 0xffff, 0x1234]
    if f == 'ri18': return [0, 0x3ffff, 0x12345]
    return [0]

FLOATY = [0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f7fffff, 0x7f800000, 0x7fffffff, 0xffffffff, 0xff800000, 0x00800000,
          0x007fffff, 0x807fffff, 0x00000001, 0x3f800001, 0x3f7fffff, 0x4b000000, 0x4effffff, 0x4f000000, 0xcf000000, 0x4f800000]
def rnd_word(rng):
    k = rng.randrange(8)
    if k < 2: return rng.getrandbits(32)
    if k == 2: return rng.choice(FLOATY)
    if k == 3: return rng.randrange(70)
    if k == 4: return -rng.randrange(70) & M32
    if k == 5: return rng.getrandbits(1) << 31 | rng.randrange(100, 155) << 23 | rng.getrandbits(23)
    if k == 6: return rng.choice([0x7fff, 0x8000, 0xffff, 0x10000, 0x7fffffff, 0x80008000, 0x7fff7fff, 0x00ff00ff, 0x80808080, 0x7f7f7f7f])
    return rng.getrandbits(1) << 31 | rng.randrange(1, 256) << 23 | rng.getrandbits(23)
def rnd_vec(rng, double):
    if double and rng.randrange(4):
        out = []
        for _ in range(2):
            e = rng.choice([0, 1, 0x7fe, 0x7ff, 1022, 1023, 1024] + [rng.randrange(900, 1150)] * 8)
            out.append(rng.getrandbits(1) << 63 | e << 52 | rng.choice([0, 1, (1 << 52) - 1, rng.getrandbits(52), rng.getrandbits(52)]))
        return jd(out)
    return jw([rnd_word(rng) for _ in range(4)])

def semantics(outdir, broken):
    rng = random.Random(1)
    base, code, recs, names = 0x1000, [], [], []
    tested = {c[0] for c in C}
    def stub(n, imm):
        pc = base + 4 * len(code)
        code.extend([enc(n, 13, 10, 11, 12, imm), enc('bi', ra=0)])
        return pc
    for k, (n, ra, rb, rc, rt, imm, exp) in enumerate(C):
        e = list(words(exp))
        if n == broken: e[3] ^= 1; broken = None
        recs.append((stub(n, imm), n, 0, *[jw(words(x)) for x in (ra, rb, rc, rt)], jw(e)))
    for n in sorted(tested):
        f = ALL[n]
        for imm in imms(n, f):
            pc = stub(n, imm)
            i = decode(code[-2], 0)
            for _ in range(40 if len(imms(n, f)) > 1 else 300):
                a, b, c, t = (rnd_vec(rng, n[0] == 'd' or n == 'frds') for _ in range(4))
                if rng.randrange(6) == 0: b = a
                recs.append((pc, n, 1, a, b, c, t, alu(i, a, b, c, t)))
    image = b''.join(struct.pack('>I', x) for x in code)
    g = spurecomp.Gen(program('test_ops', base, image, range(base, base + len(image), 8), base + len(image)))
    files = g.write(outdir)
    with open(os.path.join(outdir, 'semantics.bin'), 'wb') as o:
        for pc, n, kind, *v in recs:
            o.write(struct.pack('<II24s', pc, kind, n.encode()) + b''.join(x.to_bytes(16, 'big') for x in v))
    print(f"semantics: {len(C)} hand-derived cases, {len(recs) - len(C)} random, {len(tested)} instructions")
    return files, tested

# ---------------------------------------------------------------- control flow
class Asm:
    def __init__(s, base): s.base, s.items, s.labels = base, [], {}
    def label(s, n): s.labels[n] = s.base + 4 * len(s.items)
    def op(s, n, rt=0, ra=0, rb=0, rc=0, imm=0, to=None, flags=0): s.items.append((n, rt, ra, rb, rc, imm, to, flags))
    def word(s, v): s.items.append(('.word', v))
    def align(s, n=4):
        while len(s.items) % n: s.op('lnop')
    def build(s):
        out, v = [], lambda x: s.labels[x] if isinstance(x, str) else x
        for k, it in enumerate(s.items):
            pc = s.base + 4 * k
            if it[0] == '.word':
                x = it[1]; out.append((v(x[0]) - v(x[1]) if isinstance(x, tuple) else v(x)) & M32); continue
            n, rt, ra, rb, rc, imm, to, flags = it
            if to is not None:
                imm = v(to) if n == 'ila' else v(to) >> 2 if n in ('bra', 'brasl', 'lqa', 'stqa') else (v(to) - pc) >> 2
            out.append(enc(n, rt, ra, rb, rc, imm) | flags)
        return b''.join(struct.pack('>I', x) for x in out)

def control_program(name, base, pic):
    s = Asm(base); o = s.op; L = s.label
    roots = []
    def fn(n): s.align(2); L(n); roots.append(n)
    ret = lambda: o('bi', ra=0)
    # r3 = sum 1..r3
    fn('sum'); o('il', 4, imm=0); L('sum1'); o('a', 4, 4, 3); o('ai', 3, 3, imm=-1); o('brnz', 3, to='sum1'); o('ori', 3, 4); ret()
    # recursive sum, one stack frame per level
    fn('rec'); o('brz', 3, to='rec0'); o('stqd', 0, 1, imm=1); o('stqd', 3, 1, imm=-2); o('ai', 1, 1, imm=-32)
    o('ai', 3, 3, imm=-1); o('brsl', 0, to='rec'); o('ai', 1, 1, imm=32); o('lqd', 4, 1, imm=-2); o('lqd', 0, 1, imm=1)
    o('a', 3, 3, 4); L('rec0'); ret()
    # two functions that tail call each other r3 times, counting in r4
    fn('ping'); o('ai', 4, 4, imm=1); o('ai', 3, 3, imm=-1); o('brz', 3, to='pingx'); o('br', to='pong'); L('pingx'); ret()
    fn('pong'); o('ai', 4, 4, imm=1); o('ai', 3, 3, imm=-1); o('brz', 3, to='pongx'); o('br', to='ping'); L('pongx'); ret()
    fn('pingpong'); o('stqd', 0, 1, imm=1); o('il', 4, imm=0); o('brsl', 0, to='ping')
    o('lqd', 0, 1, imm=1); o('ori', 3, 4); ret()
    # GCC style jump table right behind the bi
    fn('table'); o('clgti', 5, 3, imm=3); o('shli', 6, 3, imm=2); o('ila', 7, to='tbl')
    if pic:
        o('brsl', 126, to='tpc'); L('tpc'); o('ila', 2, to='tpc'); o('sf', 126, 2, 126); o('a', 7, 7, 126)
    o('a', 8, 6, 7); o('lqx', 9, 6, 7); o('rotqby', 2, 9, 8)
    if pic: o('a', 2, 2, 7)
    o('brnz', 5, to='tdef'); o('bi', ra=2)
    L('tbl')
    for c in ('t0', 't1', 't2', 't1'): s.word((c, 'tbl') if pic else c)
    L('t0'); o('il', 3, imm=100); ret(); L('t1'); o('il', 3, imm=101); ret(); L('t2'); o('il', 3, imm=102); ret()
    L('tdef'); o('il', 3, imm=-1); ret()
    # indirect call to the address in r4 with argument r3
    fn('icall'); o('stqd', 0, 1, imm=1); o('ai', 1, 1, imm=-32); o('bisl', 0, 4); o('ai', 1, 1, imm=32); o('lqd', 0, 1, imm=1); ret()
    # outer calls middle calls inner; inner returns straight to outer (like longjmp)
    fn('lj'); o('stqd', 0, 1, imm=1); o('il', 5, imm=1); o('brsl', 0, to='ljmid'); o('ai', 3, 5, imm=16); o('lqd', 0, 1, imm=1); ret()
    fn('ljmid'); o('ori', 80, 0); o('brsl', 0, to='ljin'); o('il', 5, imm=999); o('bi', ra=80)
    fn('ljin'); o('ai', 5, 5, imm=1); o('bi', ra=80)
    # link register loaded by hand, then a plain branch
    fn('mlink'); o('stqd', 0, 1, imm=1); o('il', 3, imm=5)
    if pic: o('brsl', 126, to='mpc'); L('mpc'); o('ila', 2, to='mpc'); o('sf', 126, 2, 126); o('ila', 0, to='mback'); o('a', 0, 0, 126)
    else: o('ila', 0, to='mback')
    o('br', to='add7'); L('mback'); o('ai', 3, 3, imm=1); o('lqd', 0, 1, imm=1); ret()
    fn('add7'); o('ai', 3, 3, imm=7); ret()
    # local store addressing: r3 = address, r4 = value; addresses wrap at 256K and ignore the low 4 bits
    fn('mem'); o('stqd', 4, 3, imm=1); o('lqx', 5, 3, 6); o('stqx', 5, 3, 7); o('lqd', 3, 3, imm=-1); ret()
    fn('memabs'); o('stqa', 4, imm=0xfff8 >> 0); o('lqa', 3, imm=0xfffa); o('stqr', 4, to='data1'); o('lqr', 5, to='data1'); ret()
    # constants the host compiler can see must not be folded with the wrong rounding mode
    fn('fold'); o('ilhu', 4, imm=0x3f80); o('ilhu', 5, imm=0x3300); o('iohl', 5, imm=1); o('fa', 3, 4, 5); o('fs', 4, 4, 5)
    o('ilhu', 6, imm=0x0040); o('fa', 5, 6, 6); ret()
    # conditional branches on word and halfword, direct and indirect; r3 = input, result bits in r4
    fn('cond'); o('il', 4, imm=0)
    for k, (d, ind) in enumerate((('brz', 0), ('brnz', 0), ('brhz', 0), ('brhnz', 0), ('biz', 1), ('binz', 1), ('bihz', 1), ('bihnz', 1))):
        if ind:
            o('ila', 9, to=f'c{k}')
            if pic: o('brsl', 126, to=f'cp{k}'); L(f'cp{k}'); o('ila', 2, to=f'cp{k}'); o('sf', 126, 2, 126); o('a', 9, 9, 126)
            o(d, 3, 9)
        else: o(d, 3, to=f'c{k}')
        o('ori', 4, 4, imm=1 << k); L(f'c{k}')
    o('ori', 3, 4); ret()
    fn('bicond'); o('il', 4, imm=1); o('biz', 3, 0); o('il', 4, imm=2); ret()
    fn('halt'); o('il', 4, imm=1); o('heqi', 0, 3, imm=7); o('il', 4, imm=2); ret()
    fn('stop'); o('il', 5, imm=1); o('stop', imm=0x123); o('ai', 5, 5, imm=1); ret()
    fn('chan'); o('wrch', 3, 16); o('wrch', 4, 17); o('wrch', 5, 18); o('wrch', 6, 19); o('wrch', 7, 20); o('wrch', 8, 21)
    o('rdch', 3, 27); o('rchcnt', 4, 29); o('wrch', 4, 28); ret()
    fn('rmode'); o('fscrwr', 0, 3); o('dfa', 5, 6, 7); o('fscrrd', 3); o('sync'); o('dsync'); ret()
    fn('ints')
    if pic: o('brsl', 2, to='i0'); L('i0'); o('ai', 2, 2, imm=8)
    else: o('ila', 2, to='i1')
    o('bi', ra=2, flags=0x80000); L('i1'); o('il', 3, imm=1); o('bi', ra=0, flags=0x40000)
    # branch to an address inside the image that is not code
    fn('wild'); o('ila', 4, to='data1')
    if pic: o('brsl', 126, to='wp'); L('wp'); o('ila', 2, to='wp'); o('sf', 126, 2, 126); o('a', 4, 4, 126)
    o('ai', 4, 4, imm=4); o('stqd', 0, 1, imm=1); o('bisl', 0, 4); o('lqd', 0, 1, imm=1); ret()
    s.align(4); text_end = base + 4 * len(s.items)
    L('data1')
    for k in range(8): s.word(0xc0000000)
    img = s.build()
    return program(name, base, img, [s.labels[r] for r in roots], text_end, pic), s.labels, roots

def control(outdir):
    files = []
    with open(os.path.join(outdir, 'control_labels.h'), 'w', newline='\n') as h:
        for name, base, pic in (('test_ctl', 0x3000, False), ('test_pic', 0x0, True)):
            p, labels, roots = control_program(name, base, pic)
            g = spurecomp.Gen(p)
            files += g.write(outdir)
            h.write(f"namespace {name} {{ constexpr uint32_t base = {base:#x}, size = {len(p.image)};\n")
            for r in roots + ['data1', 'mback']: h.write(f"constexpr uint32_t {r if r != 'stop' else 'stop_'} = {labels[r]:#x};\n")
            h.write("constexpr unsigned char image[] = {" + ",".join(map(str, p.image)) + "};\n}\n")
    return files

# ---------------------------------------------------------------- real functions, model against native
STOP = 0x200
def differential(eboot, outdir, tries=4, limit=2500):
    rng = random.Random(7)
    fill = random.Random(3).randbytes(0x40000)
    open(os.path.join(outdir, 'fill.bin'), 'wb').write(fill)
    n_cases, why, steps, covered, total_fn, ops = 0, {}, 0, 0, 0, set()
    per, wild = {}, {}
    out = open(os.path.join(outdir, 'diff.bin'), 'wb')
    plist = programs.scan(eboot)
    PW = lambda n, a: next(p for p in plist if p.name == n).word(a)
    for idx, p in enumerate(plist):
        g = spurecomp.Gen(p)
        load = p.base if not p.pic else 0x1230 & ~15
        delta = load - p.base
        ls = bytearray(fill); ls[load:load + len(p.image)] = p.image
        end = load + p.mem_size
        ls[load + len(p.image):end] = bytes(end - load - len(p.image))
        const = [(b + delta, e + delta) for b, e in p.text + g.ro]
        if p.kind == 'elf' or p.kind == 'policy': const.append((load, load + 0x10))
        store_ok = lambda a: not any(b < a + 16 and a < e for b, e in const) or (p.kind in ('wws', 'policy', 'spursjob') and
            a - delta in g.stored and not any(a - delta + k in g.an.insn for k in (0, 4, 8, 12)))
        fetch_ok = lambda a: load <= a < load + len(p.image) or p.name == 'policy0' and 0x3fec0 <= a < 0x40000
        free = (end + 0x100 & ~15, 0x3c000)
        if free[0] >= free[1] - 0x1000: free = (0x3a000, 0x3c000)
        ok = 0
        for f in sorted(g.funcs):
            total_fn += 1; hit = False
            for _ in range(tries):
                regs = []
                for r in range(128):
                    k = rng.randrange(10)
                    if k < 4: v = jw([rng.randrange(*free) & ~15] * 4)
                    elif k == 4: v = jw([rng.randrange(*free) for _ in range(4)])
                    elif k == 5: v = jw([rng.randrange(1, 9)] * 4)
                    elif k == 6: v = jw([rng.getrandbits(1) << 31 | rng.randrange(120, 135) << 23 | rng.getrandbits(23) for _ in range(4)])
                    elif k == 7: v = 0
                    elif k == 8: v = jw([rng.randrange(256)] * 4)
                    else: v = rnd_vec(rng, False)
                    regs.append(v)
                regs[0] = STOP << 96; regs[1] = jw([0x3e000] * 4); regs[126] = jw([delta] * 4)
                m = Machine(ls, regs, f + delta, STOP); m.fetch_ok, m.store_ok = fetch_ok, store_ok
                try:
                    m.run(limit)
                    # Random data used as a function pointer. Listed so that a missed entry point would show.
                    bad = [(x - delta, y - delta) for x, y in m.wild if y - delta not in g.enterable and
                           y - delta not in g.an.jumps.get(x - delta, ())]
                    for x, y in bad: wild.setdefault((p.name, x), set()).add(y)
                    if bad: raise Stop('jump into the middle of code')
                    if m.called_stop: raise Stop('call to the stop address')
                except (Stop, NotImplementedError) as e: why[str(e)] = why.get(str(e), 0) + 1; continue
                hit = True; ok += 1; steps += m.steps
                log = zlib.crc32(b''.join(struct.pack('<I', x) for x in m.log))
                out.write(struct.pack('<IIIIIIII', idx, load, f + delta, m.steps, m.chan, log, zlib.crc32(bytes(m.ls)), 0))
                out.write(b''.join(x.to_bytes(16, 'big') for x in regs) + b''.join(x.to_bytes(16, 'big') for x in m.r))
                n_cases += 1
            covered += hit
            if (p.name, f) == ('policy0', 0xa2c): print('interrupt entry with generated register save code:', 'covered' if hit else 'NOT covered')
        per[p.name] = ok
    out.close()
    print(f"differential: {n_cases} runs, {steps} instructions, {covered}/{total_fn} functions completed; not usable: {why}")
    print('jumps into the middle of code come from:', [(n, text(decode(PW(n, a), a)), hex(a), [hex(x) for x in sorted(t)][:4]) for (n, a), t in sorted(wild.items())])

if __name__ == '__main__':
    eboot, outdir = sys.argv[1:3]
    broken = sys.argv[sys.argv.index('--break') + 1] if '--break' in sys.argv else None
    os.makedirs(outdir, exist_ok=True)
    f1, tested = semantics(outdir, broken)
    f2 = control(outdir)
    open(os.path.join(outdir, 'files.cmake'), 'w').write("set(TEST_PROGRAMS\n" + "".join(f"  {f}\n" for f in f1 + f2) + ")\n")
    if eboot == '--synthetic-only':
        sys.exit(0)
    # every instruction in the shipped programs must be covered by a hand-derived case or a control test
    ctl = {'lqd', 'stqd', 'lqx', 'stqx', 'lqa', 'stqa', 'lqr', 'stqr', 'br', 'bra', 'brsl', 'brasl', 'bi', 'bisl', 'brz', 'brnz', 'brhz',
           'brhnz', 'biz', 'binz', 'bihz', 'bihnz', 'stop', 'heqi', 'rdch', 'wrch', 'rchcnt', 'nop', 'lnop', 'hbr', 'hbra', 'hbrr', 'fscrwr', 'fscrrd', 'sync', 'dsync'}
    used = set()
    for p in programs.scan(eboot): used |= {i.name for i in spurecomp.Analysis(p).insn.values()}
    print("used by the programs but not directly tested:", sorted(used - tested - ctl))
    if '--nodiff' not in sys.argv:
        t = time.time(); differential(eboot, outdir); print(f"{time.time() - t:.0f}s")
