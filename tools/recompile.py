"""Static recompiler: PS-X EXE and its overlays (MIPS R3000A) -> C.

Usage: python recompile.py <profiles/ID> <build/ID>
(after prepare_disc.py has extracted the executable into build/ID/extracted)

Each guest function becomes `void f_XXXXXXXX(CPU *c)` (overlay functions:
`ovNNN_XXXXXXXX`). Direct calls become
C calls, indirect calls go through call_addr() (runtime dispatch, which falls
back to the interpreter for code that was not recompiled).
"""
import os
import re
import struct
import sys

RA = 31
FILES_PER_CHUNK = 400


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


class Image:
    def __init__(self, path=None, raw=None, base=None):
        self.jt_addr = {}                    # jr address -> jump table address
        if raw is not None:                  # overlay: raw bytes loaded at base
            self.entry, self.gp, self.base, self.size = 0, 0, base, len(raw) & ~3
            self.data = raw[:self.size]
            self.end = self.base + self.size
            self.code_lo, self.code_hi = self.base, self.end
            return
        d = open(path, 'rb').read()
        assert d[:8] == b'PS-X EXE'
        (self.entry, self.gp, self.base, self.size) = struct.unpack_from('<4I', d, 0x10)
        self.data = d[0x800:0x800 + self.size]
        self.end = self.base + self.size
        # Psy-Q layout is .rdata .text .data: find the code range. Start =
        # lowest jal target, end = just past the last `jr ra` + delay slot.
        self.code_lo, self.code_hi = self.base, self.end
        jal = []
        last_ret = self.base
        for o in range(0, len(self.data) - 3, 4):
            w = struct.unpack_from('<I', self.data, o)[0]
            if w == 0x03E00008:
                last_ret = self.base + o
            if w >> 26 == 3:
                t = ((self.base + o + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                if self.base <= t < self.end:
                    jal.append(t)
        self.code_lo = min(jal)
        self.code_hi = last_ret + 8

    def word(self, a):
        o = a - self.base
        if 0 <= o <= len(self.data) - 4:
            return struct.unpack_from('<I', self.data, o)[0]
        return None

    def in_text(self, a):
        return self.code_lo <= a < self.code_hi and (a & 3) == 0

    def looks_like_start(self, a):
        """Heuristic for addresses found via pointers rather than jal."""
        if not self.in_text(a):
            return False
        w = self.word(a)
        if (w & 0xFFFF0000) == 0x27BD0000 and (w & 0x8000):
            return True                      # addiu sp, sp, -N
        p = a - 8
        while p >= self.code_lo and self.word(p + 4) == 0 and self.word(p) == 0:
            p -= 4                           # skip alignment padding
        pw = self.word(p)
        if pw is None:
            return False
        if pw == 0x03E00008 or (pw >> 26) == 2 or (pw & 0xFC1FFFFF) == 0x00000008:
            return True                      # previous code ended with jr / j
        return a == self.code_lo


def dec(w):
    return dict(op=w >> 26, rs=(w >> 21) & 31, rt=(w >> 16) & 31, rd=(w >> 11) & 31,
                sa=(w >> 6) & 31, fn=w & 63, imm=w & 0xFFFF, tgt=w & 0x3FFFFFF)


# Classification -----------------------------------------------------------

def kind(w, a):
    """Return (type, targets). type in: none, branch, jump, call, jr, jalr, ret."""
    i = dec(w)
    op = i['op']
    if op == 0:
        if i['fn'] == 8:
            return ('ret', None) if i['rs'] == RA else ('jr', None)
        if i['fn'] == 9:
            return ('jalr', None)
        return ('none', None)
    if op == 1:
        t = (a + 4 + (sx16(i['imm']) << 2)) & 0xFFFFFFFF
        if i['rt'] in (0x10, 0x11):
            return ('callbr', t)   # BLTZAL/BGEZAL
        return ('branch', t)
    if op == 2:
        return ('jump', ((a + 4) & 0xF0000000) | (i['tgt'] << 2))
    if op == 3:
        return ('call', ((a + 4) & 0xF0000000) | (i['tgt'] << 2))
    if 4 <= op <= 7:
        return ('branch', (a + 4 + (sx16(i['imm']) << 2)) & 0xFFFFFFFF)
    return ('none', None)


def find_jump_table(img, a, reg):
    """Backtrack from `jr reg` at a to find a GCC switch table. Returns list or None."""
    lw_off = None
    base_reg = None
    look = a - 4
    steps = 0
    while steps < 24 and img.in_text(look):
        w = img.word(look)
        i = dec(w)
        if lw_off is None:
            if i['op'] == 0x23 and i['rt'] == reg:
                lw_off = sx16(i['imm'])
                base_reg = i['rs']
        look -= 4
        steps += 1
    if lw_off is None:
        return None
    # Find lui feeding base (base may be addu of lui reg and index).
    hi = None
    lo_add = 0
    bound = None
    look = a - 4
    regs = {base_reg}
    for _ in range(32):
        if not img.in_text(look):
            break
        i = dec(img.word(look))
        if i['op'] == 0 and i['fn'] == 0x21 and i['rd'] in regs:
            regs |= {i['rs'], i['rt']}
        elif i['op'] == 0x09 and i['rt'] in regs and i['rs'] == i['rt'] and hi is None:
            lo_add += sx16(i['imm'])
        elif i['op'] == 0x0F and i['rt'] in regs and hi is None:
            hi = i['imm'] << 16
        elif i['op'] == 0x0B and bound is None:   # sltiu
            bound = i['imm']
        look -= 4
    if hi is None:
        return None
    table = (hi + lo_add + lw_off) & 0xFFFFFFFF
    img.jt_addr[a] = table
    n = bound if bound else 512
    out = []
    for k in range(n):
        v = img.word(table + k * 4)
        if v is None or not img.in_text(v) or abs(v - a) > 0x10000:
            if bound:
                return None
            break
        out.append(v)
    return out or None


# Discovery ----------------------------------------------------------------

def clean_start(img, v):
    """v is a believable function start: the walked-back start of a nearby
    stack-frame prologue, or code right after a `jr ra` (leaf functions)."""
    if not img.in_text(v):
        return False
    for k in range(8):
        w = img.word(v + 4 * k)
        if w is None:
            break
        if (w & 0xFFFF8000) == 0x27BD8000:
            return prologue_start(img, v + 4 * k) == v
        if k and kind(w, v + 4 * k)[0] != 'none':
            break
    return is_start(img, v)


def scan_seeds(img):
    """Seeds for the executable: entry point, stack-frame prologues (walked
    back to the real start), and pointers / lui+addiu constants that land on
    a clean start. Calls are followed later from explored code only (a data
    word can look like a jal)."""
    seeds = {img.entry}
    for o in range(0, len(img.data) - 3, 4):
        a = img.base + o
        w = struct.unpack_from('<I', img.data, o)[0]
        if (w & 0xFFFF8000) == 0x27BD8000 and img.in_text(a):
            s = prologue_start(img, a)
            if s is not None:
                seeds.add(s)
        if clean_start(img, w):              # pointer (data word) to a function
            seeds.add(w)
    lui = {}
    for o in range(0, len(img.data) - 3, 4):
        i = dec(struct.unpack_from('<I', img.data, o)[0])
        if i['op'] == 0x0F:
            lui[i['rt']] = i['imm'] << 16
        elif i['op'] in (0x09, 0x0D) and i['rs'] in lui:
            v = (lui[i['rs']] + (sx16(i['imm']) if i['op'] == 0x09 else i['imm'])) & 0xFFFFFFFF
            if clean_start(img, v):
                seeds.add(v)
    return seeds


def explore(img, start, funcs):
    """Return (addrs set, labels set, jumptables dict) for the function at start."""
    addrs = set()
    labels = {start}
    jts = {}
    work = [start]
    while work:
        a = work.pop()
        while img.in_text(a) and a not in addrs:
            addrs.add(a)
            w = img.word(a)
            k, t = kind(w, a)
            if k == 'none':
                a += 4
                continue
            if k in ('branch', 'callbr'):
                if img.in_text(t):
                    labels.add(t)
                    work.append(t)
                a += 8
                labels.add(a)
                continue
            if k == 'call' or k == 'jalr':
                a += 8
                continue
            if k == 'jump':
                if t in funcs and t != start:
                    break
                if img.in_text(t):
                    labels.add(t)
                    work.append(t)
                break
            if k == 'jr':
                tab = find_jump_table(img, a, dec(w)['rs'])
                if tab:
                    jts[a] = tab
                    for x in tab:
                        labels.add(x)
                        work.append(x)
                break
            if k == 'ret':
                break
    return addrs, labels, jts


# Code generation ----------------------------------------------------------

def R(n):
    return '0u' if n == 0 else f'c->r[{n}]'


def S(n):
    return '0' if n == 0 else f'(int32_t)c->r[{n}]'


def asg(n, expr):
    return '' if n == 0 else f'c->r[{n}] = {expr};'


def ea(i):
    off = sx16(i['imm']) & 0xFFFFFFFF
    return f'({R(i["rs"])} + 0x{off:X}u)'


def emit_simple(w, a):
    """C for a non-control-flow instruction (also used for delay slots)."""
    if w == 0:
        return ''
    i = dec(w)
    op, rs, rt, rd, sa, fn, imm = (i[k] for k in ('op', 'rs', 'rt', 'rd', 'sa', 'fn', 'imm'))
    simm = sx16(imm)
    if op == 0:
        if fn == 0x00: return asg(rd, f'{R(rt)} << {sa}')
        if fn == 0x02: return asg(rd, f'{R(rt)} >> {sa}')
        if fn == 0x03: return asg(rd, f'(uint32_t)({S(rt)} >> {sa})')
        if fn == 0x04: return asg(rd, f'{R(rt)} << ({R(rs)} & 31)')
        if fn == 0x06: return asg(rd, f'{R(rt)} >> ({R(rs)} & 31)')
        if fn == 0x07: return asg(rd, f'(uint32_t)({S(rt)} >> ({R(rs)} & 31))')
        if fn == 0x0C: return f'do_syscall(c, 0x{a:08X}u);'
        if fn == 0x0D: return f'do_break(c, 0x{a:08X}u);'
        if fn == 0x10: return asg(rd, 'c->hi')
        if fn == 0x11: return f'c->hi = {R(rs)};'
        if fn == 0x12: return asg(rd, 'c->lo')
        if fn == 0x13: return f'c->lo = {R(rs)};'
        if fn == 0x18: return f'{{ int64_t m = (int64_t){S(rs)} * {S(rt)}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}'
        if fn == 0x19: return f'{{ uint64_t m = (uint64_t){R(rs)} * {R(rt)}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}'
        if fn == 0x1A: return f'op_div(c, {R(rs)}, {R(rt)});'
        if fn == 0x1B: return f'op_divu(c, {R(rs)}, {R(rt)});'
        if fn in (0x20, 0x21): return asg(rd, f'{R(rs)} + {R(rt)}')
        if fn in (0x22, 0x23): return asg(rd, f'{R(rs)} - {R(rt)}')
        if fn == 0x24: return asg(rd, f'{R(rs)} & {R(rt)}')
        if fn == 0x25: return asg(rd, f'{R(rs)} | {R(rt)}')
        if fn == 0x26: return asg(rd, f'{R(rs)} ^ {R(rt)}')
        if fn == 0x27: return asg(rd, f'~({R(rs)} | {R(rt)})')
        if fn == 0x2A: return asg(rd, f'({S(rs)} < {S(rt)}) ? 1u : 0u')
        if fn == 0x2B: return asg(rd, f'({R(rs)} < {R(rt)}) ? 1u : 0u')
        return f'bad_insn(c, 0x{a:08X}u, 0x{w:08X}u);'
    if op in (0x08, 0x09): return asg(rt, f'{R(rs)} + 0x{simm & 0xFFFFFFFF:X}u')
    if op == 0x0A: return asg(rt, f'({S(rs)} < {simm}) ? 1u : 0u')
    if op == 0x0B: return asg(rt, f'({R(rs)} < 0x{simm & 0xFFFFFFFF:X}u) ? 1u : 0u')
    if op == 0x0C: return asg(rt, f'{R(rs)} & 0x{imm:X}u')
    if op == 0x0D: return asg(rt, f'{R(rs)} | 0x{imm:X}u')
    if op == 0x0E: return asg(rt, f'{R(rs)} ^ 0x{imm:X}u')
    if op == 0x0F: return asg(rt, f'0x{imm << 16:X}u')
    if op == 0x10:
        if rs == 0: return asg(rt, f'c->cop0[{rd}]')
        if rs == 4: return f'cop0_write(c, {rd}, {R(rt)});'
        if rs == 0x10 and fn == 0x10: return 'op_rfe(c);'
        return f'bad_insn(c, 0x{a:08X}u, 0x{w:08X}u);'
    if op == 0x12:
        if rs == 0: return asg(rt, f'gte_read_data({rd})')
        if rs == 2: return asg(rt, f'gte_read_ctrl({rd})')
        if rs == 4: return f'gte_write_data({rd}, {R(rt)});'
        if rs == 6: return f'gte_write_ctrl({rd}, {R(rt)});'
        if rs & 0x10: return f'gte_command(0x{w & 0x1FFFFFF:X}u);'
        return f'bad_insn(c, 0x{a:08X}u, 0x{w:08X}u);'
    E = ea(i)
    if op == 0x20: return asg(rt, f'(uint32_t)(int8_t)mem_r8({E})') if rt else f'mem_r8({E});'
    if op == 0x21: return asg(rt, f'(uint32_t)(int16_t)mem_r16({E})') if rt else f'mem_r16({E});'
    if op == 0x22: return asg(rt, f'op_lwl({R(rt)}, {E})') if rt else ''
    if op == 0x23: return asg(rt, f'mem_r32({E})') if rt else f'mem_r32({E});'
    if op == 0x24: return asg(rt, f'mem_r8({E})') if rt else f'mem_r8({E});'
    if op == 0x25: return asg(rt, f'mem_r16({E})') if rt else f'mem_r16({E});'
    if op == 0x26: return asg(rt, f'op_lwr({R(rt)}, {E})') if rt else ''
    if op == 0x28: return f'mem_w8({E}, {R(rt)});'
    if op == 0x29: return f'mem_w16({E}, {R(rt)});'
    if op == 0x2A: return f'op_swl({R(rt)}, {E});'
    if op == 0x2B: return f'mem_w32({E}, {R(rt)});'
    if op == 0x2E: return f'op_swr({R(rt)}, {E});'
    if op == 0x32: return f'gte_write_data({rt}, mem_r32({E}));'
    if op == 0x3A: return f'mem_w32({E}, gte_read_data({rt}));'
    return f'bad_insn(c, 0x{a:08X}u, 0x{w:08X}u);'


def branch_cond(w):
    i = dec(w)
    op, rs, rt = i['op'], i['rs'], i['rt']
    if op == 4: return f'{R(rs)} == {R(rt)}'
    if op == 5: return f'{R(rs)} != {R(rt)}'
    if op == 6: return f'{S(rs)} <= 0'
    if op == 7: return f'{S(rs)} > 0'
    if op == 1:
        if rt & 1: return f'{S(rs)} >= 0'
        return f'{S(rs)} < 0'
    raise ValueError


# Load delay slot ------------------------------------------------------------
# On the R3000 the instruction after a load (or a move from a coprocessor)
# still sees the register's old value. Compiled code never depends on that,
# but hand-written assembly does, e.g. a load in a loop branch's delay slot
# whose register the loop head reads (an earlier 3D fighting game's vertex loop). Such a case is
# emitted specially: the first instruction at the branch target runs with the
# old value, then the load is committed.

def load_dest(w):
    """Register written by a delayed load (0 if w is not one)."""
    op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
    if 0x20 <= op <= 0x26 or (op == 0x12 and rs in (0, 2)) or (op == 0x10 and rs == 0):
        return rt
    return 0


def reg_reads(w):
    op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
    if op == 0:
        return {rs, rt}
    if op in (4, 5) or 0x28 <= op <= 0x2E:
        return {rs, rt}
    if op in (1, 6, 7) or 8 <= op <= 15 or 0x20 <= op <= 0x26 or op in (0x32, 0x3A):
        return {rs} | ({rt} if op in (0x22, 0x26) else set())
    if op in (0x10, 0x12) and rs in (4, 6):
        return {rt}
    return set()


def reg_write(w):
    op, rs, rt, rd, fn = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, w & 63
    if op == 0:
        return rd if fn not in (0x08, 0x0C, 0x0D, 0x11, 0x13, 0x18, 0x19, 0x1A, 0x1B) else 0
    if 8 <= op <= 15 or 0x20 <= op <= 0x26:
        return rt
    if op in (0x10, 0x12) and rs in (0, 2):
        return rt
    return 0


def delay_hazards(img, order, addrs, start, funcs):
    """branch address -> (reg, load expression, hazard at target, at fall-through)."""
    out = {}
    for a in order:
        k, t = kind(img.word(a), a)
        if k not in ('branch', 'jump'):
            continue
        sw = img.word(a + 4)
        dst = load_dest(sw) if sw is not None else 0
        if not dst:
            continue
        code = emit_simple(sw, a + 4)
        pre = f'c->r[{dst}] = '
        if not (code.startswith(pre) and code.endswith(';')):
            continue
        expr = code[len(pre):-1]

        def hazard_at(x):
            wx = img.word(x)
            return (x in addrs and wx is not None and kind(wx, x)[0] == 'none' and dst in reg_reads(wx)
                    and reg_write(wx) != dst and (x + 4) in addrs)
        ht = hazard_at(t) and not (t in funcs and t != start)
        hf = k == 'branch' and hazard_at(a + 8)
        if ht or hf:
            out[a] = (dst, expr, ht, hf)
    return out


def gen_function(img, start, funcs, out):
    addrs, labels, jts = explore(img, start, funcs)
    order = sorted(addrs)
    pos = {a: n for n, a in enumerate(order)}
    hz = delay_hazards(img, order, addrs, start, funcs)
    for a, (_, _, ht, hf) in hz.items():
        if ht:
            labels.add(kind(img.word(a), a)[1] + 4)
        if hf:
            labels.add(a + 12)
    FALL = ('branch', 'callbr', 'call', 'jalr')
    # Any fallthrough whose successor is not emitted right after needs a label.
    for n, a in enumerate(order):
        k, _ = kind(img.word(a), a)
        nxt = order[n + 1] if n + 1 < len(order) else None
        if k == 'none':
            if nxt != a + 4:
                labels.add(a + 4)
        elif k in FALL and nxt != a + 8:
            labels.add(a + 8)
    name = funcs[start]
    out.append(f'void {name}(CPU *c) {{')
    # entry_ra: the return address on entry; jumps that leave the generated
    # code continue this function in the interpreter until it returns there.
    out.append('  const uint32_t entry_ra = c->r[31];')
    out.append('  CHECK_EVENTS(c);')
    if order[0] != start:
        out.append(f'  goto L_{start:08X};')
    pending = 0

    def flush():
        nonlocal pending
        if pending:
            out.append(f'  ADD_CYC(c, {pending});')
            pending = 0

    def slot_code(a):
        w = img.word(a + 4)
        if w is None:
            return ''
        k, _ = kind(w, a + 4)
        if k != 'none':
            return f'/* branch in delay slot @{a + 4:08X} */'
        return emit_simple(w, a + 4)

    def jump_to(t, a):
        """Code that transfers control to t (no return afterwards needed)."""
        if t in addrs and not (t in funcs and t != start):
            back = 'CHECK_EVENTS(c); ' if t <= a else ''
            return f'{{ {back}goto L_{t:08X}; }}'
        if funcs.get(t):
            TAIL_EDGES.add((funcs[start], funcs[t]))
            return f'{{ {funcs[t]}(c); return; }}'
        return f'{{ jump_addr(c, 0x{t:08X}u, entry_ra); return; }}'

    for n, a in enumerate(order):
        if a in labels:
            flush()
            out.append(f' L_{a:08X}:;')
        w = img.word(a)
        k, t = kind(w, a)
        nxt = order[n + 1] if n + 1 < len(order) else None
        pending += 1
        if k == 'none':
            code = emit_simple(w, a)
            if code:
                out.append(f'  {code}')
            if nxt != a + 4:
                flush()
                out.append(f'  {jump_to(a + 4, a)}')
            continue
        pending += 1
        slot = slot_code(a)
        if a in hz:                          # load in the delay slot read right after the branch
            dst, expr, ht, hf = hz[a]
            DELAY_FIXES.append(f'{funcs[start]} @{a:08X}')
            flush()
            cond = branch_cond(w) if k == 'branch' else '1'
            back = 'CHECK_EVENTS(c); ' if t <= a else ''
            out.append(f'  {{ int cc = {cond};')
            out.append(f'    uint32_t ldv = {expr};')
            if ht:
                out.append(f'    if (cc) {{ {back}{emit_simple(img.word(t), t)} c->r[{dst}] = ldv; goto L_{t + 4:08X}; }}')
            else:
                out.append(f'    if (cc) {{ c->r[{dst}] = ldv; {jump_to(t, a)} }}')
            if hf:
                out.append(f'    {emit_simple(img.word(a + 8), a + 8)} c->r[{dst}] = ldv; goto L_{a + 12:08X}; }}')
            else:
                out.append(f'    c->r[{dst}] = ldv; }}')
                if k == 'branch' and nxt != a + 8:
                    out.append(f'  {jump_to(a + 8, a)}')
            continue
        if k in ('branch', 'callbr'):
            cond = branch_cond(w)
            flush()
            out.append(f'  {{ int cc = {cond};')
            if k == 'callbr':
                out.append(f'    c->r[31] = 0x{a + 8:08X}u;')
            if slot:
                out.append(f'    {slot}')
            if k == 'callbr':
                out.append(f'    if (cc) call_addr(c, 0x{t:08X}u); }}')
            else:
                out.append(f'    if (cc) {jump_to(t, a)} }}')
        elif k == 'call':
            out.append(f'  c->r[31] = 0x{a + 8:08X}u;')
            if slot:
                out.append(f'  {slot}')
            flush()
            out.append(f'  {funcs[t]}(c);' if funcs.get(t) else f'  call_addr(c, 0x{t:08X}u);')
        elif k == 'jalr':
            i = dec(w)
            out.append(f'  {{ uint32_t tg = {R(i["rs"])};')
            if i['rd']:
                out.append(f'    c->r[{i["rd"]}] = 0x{a + 8:08X}u;')
            if slot:
                out.append(f'    {slot}')
            flush()
            out.append('    call_addr(c, tg); }')
        elif k == 'jump':
            if slot:
                out.append(f'  {slot}')
            flush()
            out.append(f'  {jump_to(t, a)}')
        elif k == 'ret':
            if slot:
                out.append(f'  {slot}')
            flush()
            out.append('  return;')
        elif k == 'jr':
            i = dec(w)
            out.append(f'  {{ uint32_t tg = {R(i["rs"])};')
            if slot:
                out.append(f'    {slot}')
            flush()
            if a in jts:
                out.append('    switch (tg) {')
                for x in sorted(set(jts[a])):
                    out.append(f'      case 0x{x:08X}u: goto L_{x:08X};')
                out.append('    }')
            else:
                out.append('    if (tg == entry_ra) return;')
            out.append('    jump_addr(c, tg, entry_ra); return; }')
        if k in FALL and nxt != a + 8:
            flush()
            out.append(f'  {jump_to(a + 8, a)}')
    flush()
    out.append('  return;')
    out.append('}')
    out.append('')
    return len(addrs), len(jts)


TAIL_EDGES = set()   # (caller name, callee name) for every C tail call emitted
DELAY_FIXES = []     # branches emitted with load-delay semantics


def tail_cycles(edges):
    """Groups of functions that tail-call each other in a cycle. In a loop,
    each pass through such a cycle nests one C call deeper (stack overflow):
    a sign that a function was split at a wrong entry point."""
    graph = {}
    for a, b in edges:
        graph.setdefault(a, set()).add(b)
        graph.setdefault(b, set())
    index, low, stack, on, out = {}, {}, [], set(), []
    counter = [0]

    def strong(v):                       # iterative Tarjan
        index[v] = low[v] = counter[0]; counter[0] += 1
        stack.append(v); on.add(v)
        work = [(v, iter(sorted(graph[v])))]
        while work:
            node, it = work[-1]
            for w in it:
                if w not in index:
                    index[w] = low[w] = counter[0]; counter[0] += 1
                    stack.append(w); on.add(w)
                    work.append((w, iter(sorted(graph[w]))))
                    break
                if w in on:
                    low[node] = min(low[node], index[w])
            else:
                work.pop()
                if work:
                    low[work[-1][0]] = min(low[work[-1][0]], low[node])
                if low[node] == index[node]:
                    comp = []
                    while True:
                        w = stack.pop(); on.discard(w); comp.append(w)
                        if w == node:
                            break
                    if len(comp) > 1:
                        out.append(sorted(comp))

    for v in sorted(graph):
        if v not in index:
            strong(v)
    return out


def closure(img, seeds, outside=None):
    """Functions reachable through jal from seeds (all inside img's text).
    Calls that leave img's text are added to `outside` (a set) if given."""
    funcs = set()
    work = sorted(seeds)
    while work:
        f = work.pop()
        if f in funcs or not img.in_text(f):
            continue
        funcs.add(f)
        addrs, _, _ = explore(img, f, set())
        for a in addrs:
            k, t = kind(img.word(a), a)
            if k == 'call' and img.in_text(t) and t not in funcs:
                work.append(t)
            elif k == 'call' and outside is not None and not img.in_text(t):
                outside.add(t)
    return sorted(funcs)


def ends_block(w):
    """`jr ra`: the instruction after its delay slot can start a function.
    (`j` and `jr reg` also occur inside functions, so they do not count.)"""
    return w == 0x03E00008


def prologue_start(img, a):
    """Start of the function whose stack-frame prologue is at a. Compilers
    often schedule a few instructions before the `addiu sp, sp, -N`, so walk
    back to just after the previous block's jump + delay slot (skipping
    alignment padding). None if no such boundary is close by."""
    for k in range(0, 8):
        s = a - 4 * k
        if not img.in_text(s):
            return None
        w = img.word(s)
        if k and (kind(w, s)[0] != 'none' or w == 0):
            return None                      # control flow / padding in between
        p = s - 8
        while img.in_text(p) and img.word(p) == 0 and img.word(p + 4) == 0:
            p -= 4                           # zero padding before the function
        if ends_block(img.word(p)) or s == img.code_lo:
            return s
    return None


def self_modifying(img, f, code=None):
    """True if the function at f stores to a constant address that holds an
    instruction of recompiled code (`code`: set of instruction addresses; by
    default anything in img's code range). Such code (e.g. copy protection
    that patches itself) cannot be compiled ahead of time and always runs in
    the interpreter, exactly as on the console."""
    addrs = sorted(explore(img, f, set())[0])
    const = {}
    for a in addrs:
        i = dec(img.word(a))
        op = i['op']
        if op == 0x0F:                                   # lui
            const[i['rt']] = i['imm'] << 16
        elif op in (0x09, 0x0D):                         # addiu / ori
            if i['rs'] in const:
                v = const[i['rs']] + (sx16(i['imm']) if op == 0x09 else i['imm'])
                const[i['rt']] = v & 0xFFFFFFFF
            else:
                const.pop(i['rt'], None)
        elif 0x28 <= op <= 0x2E:                         # stores
            if i['rs'] in const:
                t = (const[i['rs']] + sx16(i['imm'])) & 0xFFFFFFFF
                if (t & ~3) in code if code is not None else img.code_lo <= t < img.code_hi:
                    return True
        elif op == 0:
            const.pop(i['rd'], None)
        elif 0x20 <= op <= 0x26 or 0x08 <= op <= 0x0E:   # loads / other ALU-imm
            const.pop(i['rt'], None)
    return False


def is_start(img, a):
    """Strict function-start test for entry points seen at runtime: a stack
    frame prologue, or code right after a return/jump. Anything else (the game
    may call into the middle of code) is left to the interpreter."""
    if img.word(a) is None or not img.in_text(a):
        return False
    p = a - 8
    while img.in_text(p) and img.word(p) == 0 and img.word(p + 4) == 0:
        p -= 4
    return ends_block(img.word(p))


def gen_functions(img, funcs, names):
    """C code for each function in funcs; returns (lines, insns, jump tables)."""
    lines, total_insn, total_jt = [], 0, 0
    for f in funcs:
        code = []
        ni, nj = gen_function(img, f, names, code)
        # Gotos to labels that ended up not emitted become dispatches.
        emitted = {ln.strip()[2:10] for ln in code if ln.startswith(' L_')}
        for ln in code:
            p = ln.find('goto L_')
            while p >= 0:
                lab = ln[p + 7:p + 15]
                if lab not in emitted:
                    ln = ln[:p] + f'{{ jump_addr(c, 0x{lab}u, entry_ra); return; }}' + ln[p + 15:]
                p = ln.find('goto L_', p + 1)
            lines.append(ln)
        total_insn += ni
        total_jt += nj
    return lines, total_insn, total_jt


# Overlays -------------------------------------------------------------------
#
# Overlays are code the game loads from the disc at runtime. Each one is
# recompiled from the plain bytes on the user's disc into its own module. The
# runtime installs a module only while RAM holds exactly the bytes it was
# compiled from (verified by hash), so data the game transforms after loading
# (e.g. decrypts) is never assumed: such code simply runs in the interpreter.

def ov_hash(words):
    """FNV-1a over 32-bit words, 64-bit. Must match ov_hash() in cpu.c."""
    h = 0xCBF29CE484222325
    for w in words:
        h = ((h ^ w) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def jal_targets(img):
    out = []
    for o in range(0, img.size - 3, 4):
        w = struct.unpack_from('<I', img.data, o)[0]
        if w >> 26 == 3:
            out.append(((img.base + o + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2))
    return out


def analyse_overlay(raw, base, exe, extra):
    """Return (Image, seeds) if raw looks like code loaded at base, else None."""
    img = Image(raw=raw, base=base)
    jals = jal_targets(img)
    ext = sum(1 for t in jals if exe.in_text(t))
    if ext < 10:
        return None
    last_ret = None
    for o in range(0, img.size - 3, 4):
        if struct.unpack_from('<I', img.data, o)[0] == 0x03E00008:
            last_ret = base + o
    if last_ret is None:
        return None
    img.code_hi = last_ret + 8
    # Seeds: only strong evidence. jal targets are followed later, from code
    # reached from these seeds (words in data can look like jal).
    seeds = set()
    for o in range(0, img.size - 3, 4):
        a = base + o
        w = struct.unpack_from('<I', img.data, o)[0]
        if (w & 0xFFFF8000) == 0x27BD8000:
            s = prologue_start(img, a)       # addiu sp, sp, -N
            if s is not None:
                seeds.add(s)
        elif img.in_text(w) and is_start(img, w):
            # plain pointer to a function: must lead to a stack-frame prologue
            for k in range(8):
                pw = img.word(w + 4 * k)
                if pw is not None and (pw & 0xFFFF8000) == 0x27BD8000:
                    if prologue_start(img, w + 4 * k) == w:
                        seeds.add(w)
                    break
    if not seeds:
        return None
    img.code_lo = min(seeds | {a for a in extra if base <= a < img.code_hi})
    return img, seeds


def with_runtime_entries(img, seeds, extra, outside=None):
    """Closure over seeds plus entry points seen at runtime (`extra`). A runtime
    entry is used if it starts cleanly or lies outside every function found so
    far; one inside a known function (the game may call into the middle of
    code) would split that function, so it stays in the interpreter."""
    funcs = set(closure(img, seeds))
    covered = set()
    for f in funcs:
        covered |= explore(img, f, set())[0]
    for a in sorted(extra):
        if a in funcs or not img.in_text(a):
            continue
        if is_start(img, a) or a not in covered:
            for f in closure(img, {a}):
                if f not in funcs:
                    funcs.add(f)
                    covered |= explore(img, f, set())[0]
    return closure(img, funcs, outside)


def read_list(path):
    out = []
    if path and os.path.exists(path):
        for ln in open(path):
            ln = ln.split('#')[0].strip()
            if ln:
                out.append(ln.split())
    return out


def jump_table_addr(img, a):
    return img.jt_addr.get(a)


def split_self_modifying(img, funcs):
    """(compiled, interpreted) split of funcs; see self_modifying()."""
    code = set()                             # every instruction we would compile
    for f in funcs:
        code |= explore(img, f, set())[0]
    sm = {f for f in funcs if self_modifying(img, f, code)}
    return [f for f in funcs if f not in sm], sorted(sm)


def write_overlay(outdir, idx, img, funcs, exe_names, interpreted=(), pfx=''):
    names = dict(exe_names)
    for f in funcs:
        names[f] = f'{pfx}_ov{idx:03d}_{f:08X}'
    for f in interpreted:
        names[f] = None                      # boundary, dispatched at runtime
    lines, ni, nj = gen_functions(img, funcs, names)
    # Hashed words: exactly the instructions (and jump tables) the generated
    # code was made from. Other bytes (data, code left to the interpreter) may
    # change at runtime without invalidating the module.
    used = set()
    for f in funcs:
        addrs, _, jts = explore(img, f, names)
        for a in addrs:
            used |= {a, a + 4}               # + delay slot
        for a, tab in jts.items():
            t0 = jump_table_addr(img, a)
            if t0 is not None:
                used |= {t0 + 4 * k for k in range(len(tab))}
    used = sorted(u for u in used if img.word(u) is not None)
    spans = []
    for u in used:
        if spans and spans[-1][1] == u:
            spans[-1][1] = u + 4
        else:
            spans.append([u, u + 4])
    h = ov_hash(img.word(u) for u in used)
    lo, hi = used[0], used[-1] + 4
    probes = [used[(len(used) - 1) * k // 7] for k in range(8)]
    with open(os.path.join(outdir, f'ov_{idx:03d}.c'), 'w') as o:
        o.write('#include "recomp.h"\n#include "funcs.h"\n\n')
        for f in funcs:
            o.write(f'void {names[f]}(CPU *c);\n')
        o.write('\n' + '\n'.join(lines) + '\n')
        o.write(f'static const FuncEntry funcs_{idx:03d}[] = {{\n')
        for f in funcs:
            o.write(f'  {{0x{f:08X}u, {names[f]}}},\n')
        o.write('};\n')
        o.write(f'static const uint32_t spans_{idx:03d}[][2] = {{\n')
        for s, e in spans:
            o.write(f'  {{0x{s:08X}u, 0x{e:08X}u}},\n')
        o.write('};\n')
        o.write(f'const Overlay {pfx}_ov_{idx:03d} = {{ "{idx:03d}", 0x{lo:08X}u, 0x{hi:08X}u, '
                f'0x{h:016X}ull,\n  {{ {", ".join(f"0x{p:08X}u" for p in probes)} }},\n'
                f'  {{ {", ".join(f"0x{img.word(p):08X}u" for p in probes)} }},\n'
                f'  {len(funcs)}, funcs_{idx:03d}, {len(spans)}, spans_{idx:03d} }};\n')
    return h, ni, nj, lo, hi


def c_str(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'


def main():
    """Usage: recompile.py <profiles/ID> <build/ID>"""
    import configparser
    game_dir, build_dir = sys.argv[1], sys.argv[2]
    prof = configparser.ConfigParser(inline_comment_prefixes=(';', '#'))
    prof.read(os.path.join(game_dir, 'profile.ini'))
    g = prof['game']
    ext_dir = os.path.join(build_dir, 'extracted')
    outdir = os.path.join(build_dir, 'gen')
    os.makedirs(outdir, exist_ok=True)
    for fn in os.listdir(outdir):
        if fn.endswith(('.c', '.h')):
            os.remove(os.path.join(outdir, fn))

    img = Image(os.path.join(ext_dir, 'exe.bin'))
    # Extra entry points: from the profile and from what the runtime saw
    # running in the interpreter (build/ID/discovered.txt, addresses only).
    extra_exe, extra_ov = set(), {}
    extra_file = None
    if prof.has_option('recomp', 'extra_funcs'):
        extra_file = os.path.join(game_dir, prof['recomp']['extra_funcs'])
    trusted = {int(row[0], 16) for row in read_list(extra_file)}   # hand-picked: taken as is
    for row in read_list(os.path.join(build_dir, 'discovered.txt')):
        if row[0] == 'exe':
            extra_exe.add(int(row[1], 16))
        elif row[0] == 'ov':
            extra_ov.setdefault(int(row[1]), set()).add(int(row[2], 16))

    # Overlays first: their calls into the executable are entry points too.
    overlays = []
    if prof.has_section('overlays'):
        base = int(prof['overlays']['base'], 16)
        ov_dir = os.path.join(ext_dir, 'overlays')
        for fn in sorted(os.listdir(ov_dir)):
            raw = open(os.path.join(ov_dir, fn), 'rb').read()
            extra = extra_ov.get(int(fn[:3]), set())
            r = analyse_overlay(raw, base, img, extra)
            if r:
                outside = set()
                ofuncs = with_runtime_entries(r[0], r[1], extra, outside)
                overlays.append((int(fn[:3]), r[0], ofuncs))
                extra_exe |= outside

    # Every symbol carries the game's prefix, so all games link into one exe.
    pfx = re.sub(r'[^A-Za-z0-9_]', '_', g['id'])
    seeds = scan_seeds(img) | {a for a in trusted if img.in_text(a)}
    funcs, interp = split_self_modifying(img, with_runtime_entries(img, seeds, extra_exe))
    names = {f: f'{pfx}_f_{f:08X}' for f in funcs}
    names.update({f: None for f in interp})
    if interp:
        print('executable: self-modifying, left to the interpreter: ' + ' '.join(f'{f:08X}' for f in interp))
    lines, total_insn, total_jt = gen_functions(img, funcs, names)
    nchunk = 0
    chunk, n = [], 0                         # split files on function boundaries
    for ln in lines:
        if ln.startswith('void ') and n and n % FILES_PER_CHUNK == 0:
            with open(os.path.join(outdir, f'recomp_{nchunk:03d}.c'), 'w') as o:
                o.write('#include "recomp.h"\n#include "funcs.h"\n\n' + '\n'.join(chunk))
            chunk, nchunk = [], nchunk + 1
        if ln.startswith('void '):
            n += 1
        chunk.append(ln)
    with open(os.path.join(outdir, f'recomp_{nchunk:03d}.c'), 'w') as o:
        o.write('#include "recomp.h"\n#include "funcs.h"\n\n' + '\n'.join(chunk))
    nchunk += 1
    with open(os.path.join(outdir, 'funcs.h'), 'w') as o:
        o.write('#pragma once\n#include "recomp.h"\n')
        for f in funcs:
            o.write(f'void {names[f]}(CPU *c);\n')
    print(f'executable: {len(funcs)} functions, {total_insn} instructions, {total_jt} jump tables, {nchunk} files')

    # Overlay modules (identical overlays are compiled once).
    seen = {}
    exe_names = {f: n for f, n in names.items() if n}
    for idx, oimg, ofuncs in overlays:
        ofuncs, ointerp = split_self_modifying(oimg, ofuncs)
        h, ni, nj, lo, hi = write_overlay(outdir, idx, oimg, ofuncs, exe_names, ointerp, pfx)
        if ointerp:
            print(f'overlay {idx:03d}: self-modifying, left to the interpreter: '
                  + ' '.join(f'{f:08X}' for f in ointerp))
        if h in seen:
            os.remove(os.path.join(outdir, f'ov_{idx:03d}.c'))
            print(f'overlay {idx:03d}: same code as {seen[h]:03d}')
            continue
        seen[h] = idx
        print(f'overlay {idx:03d}: {lo:08X}-{hi:08X} {len(ofuncs)} functions, {ni} instructions, hash {h:016X}')
    # The game module: everything the runtime needs to run this game.
    with open(os.path.join(outdir, 'module.c'), 'w') as o:
        o.write('#include "recomp.h"\n#include "funcs.h"\n\n')
        o.write(f'static const FuncEntry funcs[] = {{\n')
        for f in funcs:
            o.write(f'  {{0x{f:08X}u, {names[f]}}},\n')
        o.write('};\n')
        for idx in seen.values():
            o.write(f'extern const Overlay {pfx}_ov_{idx:03d};\n')
        o.write('static const Overlay *const overlays[] = {\n')
        for idx in seen.values():
            o.write(f'  &{pfx}_ov_{idx:03d},\n')
        o.write('  0\n};\n')
        o.write(f'const GameModule {pfx}_module = {{\n'
                f'  PLATFORM_PS1, {c_str(g["id"])}, {c_str(g["title"])}, {c_str(g.get("release", ""))},\n'
                f'  {c_str(g["exe"])}, {c_str(g["exe_sha1"].lower())}, {1 if g.getboolean("require_sbi", False) else 0},\n'
                f'  0x{img.entry:08X}u, 0x{img.gp:08X}u, 0x{img.code_lo:08X}u, 0x{img.code_hi:08X}u,\n'
                f'  {len(funcs)}, funcs, {len(seen)}, overlays\n}};\n')
    with open(os.path.join(build_dir, 'module.txt'), 'w') as o:
        o.write(pfx + '\n')                  # read by tools/registry.py
    print(f'overlays: {len(seen)} modules')
    cycles = tail_cycles(TAIL_EDGES)
    print(f'tail-call edges: {len(TAIL_EDGES)}, cycles: {len(cycles)}')
    print(f'load-delay branches: {len(DELAY_FIXES)}' + (' (' + ', '.join(DELAY_FIXES[:20]) + ')' if DELAY_FIXES else ''))
    for comp in cycles:
        print('  WARNING tail-call cycle (possible wrong split): ' + ' '.join(comp))


if __name__ == '__main__':
    main()
