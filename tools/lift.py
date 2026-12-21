#!/usr/bin/env python3
"""Lift R4's MIPS code into lean C (no timing model, no instrumentation).

Every guest function becomes `void f_<addr>(void)` (main executable) or `void o<id>_<addr>(void)` (an R4.BIN code
module, all of which load at 0x801149A8). Registers live in `cpu.r[]`, memory goes through the inline accessors in
runtime/cpu.h, GTE instructions call XL's gte.c, and addresses listed in data/hle.txt are served by native code
instead of the lifted body.

Branches inside a function are gotos; a jump to another function is a guaranteed tail call (TAIL), so splitting a
function in two is always correct, only slower. Indirect calls and jumps that are not resolved jump tables go through
dispatch(), which aborts with the address when it doesn't know it (add it to data/seeds.txt).

usage: lift.py [--check]     (reads data/disc, writes gen/)
"""
import os
import re
import struct
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from localize import localize
ROOT = os.path.dirname(HERE)
DATA = os.path.join(ROOT, 'data')
GEN = os.environ.get('R4_GEN') or os.path.join(ROOT, 'gen')
CHECK_SAVED = bool(os.environ.get('R4_CHECK_SAVED'))

EXE_BASE = 0x80010000
EXE_CODE = (0x80012200, 0x8009E150)
OVL_BASE = 0x801149A8
MODULE_IDS = [6, 8, 9, 10, 11, 12, 13, 14, 15]

REG = ['r0', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3', 't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
       's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7', 't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra']


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


class Image:
    def __init__(self, name, prefix, base, blob, code_lo, code_hi, module=None):
        self.name, self.prefix, self.base = name, prefix, base
        self.words = struct.unpack('<%dI' % (len(blob) // 4), blob[:len(blob) // 4 * 4])
        self.lo, self.hi = code_lo, code_hi
        self.module = module
        self.entries = set()

    def word(self, a):
        return self.words[(a - self.base) // 4]

    def has(self, a):
        return self.base <= a < self.base + 4 * len(self.words)

    def in_code(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def fname(self, a):
        return '%s_%08x' % (self.prefix, a)


# ---------------------------------------------------------------- decoding helpers

def op(x): return x >> 26
def rs(x): return (x >> 21) & 31
def rt(x): return (x >> 16) & 31
def rd(x): return (x >> 11) & 31
def sa(x): return (x >> 6) & 31
def fn(x): return x & 63
def imm(x): return x & 0xFFFF


def branch_target(a, x):
    return (a + 4 + 4 * sx16(imm(x))) & 0xFFFFFFFF


def jump_target(a, x):
    return ((a + 4) & 0xF0000000) | ((x & 0x3FFFFFF) << 2)


def kind(x):
    """'b' conditional branch, 'bal' branch and link, 'j', 'jal', 'jr', 'jalr', or None."""
    o = op(x)
    if o == 0:
        if fn(x) == 8:
            return 'jr'
        if fn(x) == 9:
            return 'jalr'
        return None
    if o == 1:
        return 'bal' if rt(x) in (0x10, 0x11) else 'b'
    if o == 2:
        return 'j'
    if o == 3:
        return 'jal'
    if o in (4, 5, 6, 7):
        return 'b'
    return None


def R(n):
    return '0u' if n == 0 else 'cpu.r[%d]' % n


def W(n, expr):
    return '' if n == 0 else 'cpu.r[%d] = %s;' % (n, expr)


def cond(x):
    o = op(x)
    s, t = R(rs(x)), R(rt(x))
    if o == 4:
        return '%s == %s' % (s, t)
    if o == 5:
        return '%s != %s' % (s, t)
    if o == 6:
        return '(int32_t)%s <= 0' % s
    if o == 7:
        return '(int32_t)%s > 0' % s
    if o == 1:
        return '(int32_t)%s %s 0' % (s, '>=' if rt(x) & 1 else '<')
    raise ValueError


def insn(a, x):
    """C for one instruction that is not a branch or jump."""
    o, s, t, d = op(x), rs(x), rt(x), rd(x)
    si, ui = sx16(imm(x)), imm(x)
    ea = '(%s + %du)' % (R(s), si & 0xFFFFFFFF) if si else R(s)
    if x == 0:
        return ''
    if o == 0:
        f = fn(x)
        S, T = R(s), R(t)
        table = {
            0x00: lambda: W(d, '%s << %d' % (T, sa(x))),
            0x02: lambda: W(d, '%s >> %d' % (T, sa(x))),
            0x03: lambda: W(d, '(uint32_t)((int32_t)%s >> %d)' % (T, sa(x))),
            0x04: lambda: W(d, '%s << (%s & 31)' % (T, S)),
            0x06: lambda: W(d, '%s >> (%s & 31)' % (T, S)),
            0x07: lambda: W(d, '(uint32_t)((int32_t)%s >> (%s & 31))' % (T, S)),
            0x0C: lambda: 'hle_syscall(0x%08xu);' % a,
            0x0D: lambda: 'hle_break(0x%08xu, %du);' % (a, (x >> 6) & 0xFFFFF),
            0x10: lambda: W(d, 'cpu.hi'),
            0x11: lambda: 'cpu.hi = %s;' % S,
            0x12: lambda: W(d, 'cpu.lo'),
            0x13: lambda: 'cpu.lo = %s;' % S,
            0x18: lambda: '{ int64_t m = (int64_t)(int32_t)%s * (int32_t)%s; cpu.lo = (uint32_t)m; '
                          'cpu.hi = (uint32_t)(m >> 32); }' % (S, T),
            0x19: lambda: '{ uint64_t m = (uint64_t)%s * %s; cpu.lo = (uint32_t)m; cpu.hi = (uint32_t)(m >> 32); }'
                          % (S, T),
            0x1A: lambda: 'mips_div(%s, %s);' % (S, T),
            0x1B: lambda: 'mips_divu(%s, %s);' % (S, T),
            0x20: lambda: W(d, '%s + %s' % (S, T)),
            0x21: lambda: W(d, '%s + %s' % (S, T)),
            0x22: lambda: W(d, '%s - %s' % (S, T)),
            0x23: lambda: W(d, '%s - %s' % (S, T)),
            0x24: lambda: W(d, '%s & %s' % (S, T)),
            0x25: lambda: W(d, '%s | %s' % (S, T)),
            0x26: lambda: W(d, '%s ^ %s' % (S, T)),
            0x27: lambda: W(d, '~(%s | %s)' % (S, T)),
            0x2A: lambda: W(d, '(uint32_t)((int32_t)%s < (int32_t)%s)' % (S, T)),
            0x2B: lambda: W(d, '(uint32_t)(%s < %s)' % (S, T)),
        }
        if f in table:
            return table[f]()
        return 'illegal(0x%08xu, 0x%08xu);' % (a, x)
    if o in (8, 9):
        return W(t, '%s + %du' % (R(s), si & 0xFFFFFFFF))
    if o == 0x0A:
        return W(t, '(uint32_t)((int32_t)%s < %d)' % (R(s), si))
    if o == 0x0B:
        return W(t, '(uint32_t)(%s < %du)' % (R(s), si & 0xFFFFFFFF))
    if o == 0x0C:
        return W(t, '%s & 0x%xu' % (R(s), ui))
    if o == 0x0D:
        return W(t, '%s | 0x%xu' % (R(s), ui))
    if o == 0x0E:
        return W(t, '%s ^ 0x%xu' % (R(s), ui))
    if o == 0x0F:
        return W(t, '0x%08xu' % (ui << 16))
    if o == 0x10:  # COP0
        if s == 0:
            return W(t, 'cpu.cop0[%d]' % d)
        if s == 4:
            return 'cop0_write(%d, %s);' % (d, R(t))
        if s == 0x10 and fn(x) == 0x10:
            return 'hle_rfe();'
        return 'illegal(0x%08xu, 0x%08xu);' % (a, x)
    if o == 0x12:  # COP2 (GTE)
        if x & (1 << 25):
            return 'GteCommand(0x%07xu);' % (x & 0x1FFFFFF)
        if s == 0:
            return W(t, '(uint32_t)GteReadData(%d)' % d)
        if s == 2:
            return W(t, '(uint32_t)GteReadControl(%d)' % d)
        if s == 4:
            return 'GteWriteData(%d, (int32_t)%s);' % (d, R(t))
        if s == 6:
            return 'GteWriteControl(%d, (int32_t)%s);' % (d, R(t))
        return 'illegal(0x%08xu, 0x%08xu);' % (a, x)
    loads = {0x20: '(uint32_t)(int32_t)(int8_t)LB(%s)', 0x24: '(uint32_t)LB(%s)',
             0x21: '(uint32_t)(int32_t)(int16_t)LH(%s)', 0x25: '(uint32_t)LH(%s)', 0x23: 'LW(%s)'}
    if o in loads:
        return W(t, loads[o] % ea)
    if o == 0x22:
        return W(t, 'LWL(%s, %s)' % (ea, R(t)))
    if o == 0x26:
        return W(t, 'LWR(%s, %s)' % (ea, R(t)))
    if o == 0x28:
        return 'SB(%s, (uint8_t)%s);' % (ea, R(t))
    if o == 0x29:
        return 'SH(%s, (uint16_t)%s);' % (ea, R(t))
    if o == 0x2B:
        return 'SW(%s, %s);' % (ea, R(t))
    if o == 0x2A:
        return 'SWL(%s, %s);' % (ea, R(t))
    if o == 0x2E:
        return 'SWR(%s, %s);' % (ea, R(t))
    if o == 0x32:
        return 'GteWriteData(%d, (int32_t)LW(%s));' % (t, ea)
    if o == 0x3A:
        return 'SW(%s, (uint32_t)GteReadData(%d));' % (ea, t)
    return 'illegal(0x%08xu, 0x%08xu);' % (a, x)


# ---------------------------------------------------------------- discovery

def load_images():
    disc = os.path.join(DATA, 'disc')
    exe = open(os.path.join(disc, 'SLUS_007.97'), 'rb').read()
    tsize = struct.unpack('<I', exe[0x1C:0x20])[0]
    images = [Image('exe', 'f', EXE_BASE, exe[0x800:0x800 + tsize], *EXE_CODE)]
    for mid in MODULE_IDS:
        blob = open(os.path.join(disc, 'ovl_%02d.bin' % mid), 'rb').read()
        images.append(Image('ovl_%02d' % mid, 'o%02d' % mid, OVL_BASE, blob, OVL_BASE + 4,
                            OVL_BASE + len(blob), module=mid))
    return images


def read_seeds(images):
    exe = images[0]
    with open(os.path.join(DATA, 'functions.txt')) as f:
        for line in f:
            line = line.split('#')[0].strip()
            if line:
                a = int(line, 16)
                if exe.in_code(a):
                    exe.entries.add(a)
    exe.entries.add(0x8007D8F4)
    path = os.path.join(DATA, 'seeds.txt')
    if os.path.exists(path):
        for line in open(path):
            line = line.split('#')[0].split()
            if len(line) >= 2:
                for im in images:
                    if im.name == line[0] and im.in_code(int(line[1], 16)):
                        im.entries.add(int(line[1], 16))


def is_prologue(x):
    return (x >> 16) == 0x27BD and x & 0x8000


def referenced_addresses(im, lo, hi):
    """Addresses built with lui + addiu/load/store in [lo, hi) (where a switch finds its table)."""
    out = set()
    his = {}
    for a in range(lo, hi, 4):
        if not im.has(a):
            break
        x = im.word(a)
        o = op(x)
        if o == 0x0F:
            his[rt(x)] = imm(x) << 16
        elif o in (0x09, 0x23, 0x21, 0x25, 0x20, 0x24) and rs(x) in his:
            out.add((his[rs(x)] + sx16(imm(x))) & 0xFFFFFFFF)
        elif o == 0x0D and rs(x) in his:
            out.add(his[rs(x)] | imm(x))
    return out


def table_at(im, addr, lo, hi, limit=None):
    """The run of code addresses (inside [lo, hi)) that starts at addr, or []."""
    targets = []
    n = 0
    while im.has(addr + 4 * n) and n < (limit or 1024):
        t = im.word(addr + 4 * n)
        if not (lo <= t < hi) or t % 4:
            break
        targets.append(t)
        n += 1
    return targets


def resolve_switch(im, entry, a):
    """Targets of the register jump at a (function entry `entry`): the tables the function addresses."""
    bound = None
    for b in range(a - 4, max(entry, a - 64) - 4, -4):
        if op(im.word(b)) == 0x0B:
            bound = imm(im.word(b))
            break
    lo = entry
    while lo > im.lo and lo > entry - 0x8000 and not (im.has(lo - 8) and im.word(lo - 8) == 0x03E00008):
        lo -= 4
    targets = []
    for ref in referenced_addresses(im, lo, a):
        if im.has(ref) and (not im.in_code(ref) or (im.module is not None and bound)):
            targets += table_at(im, ref, lo, a + 0x8000, bound)
    return sorted(set(targets))


def traverse(im, entry, entries, exe):
    """Instructions reachable from entry without calls. Returns (body, jal targets, unresolved jr)."""
    body = set()
    calls = set()
    switches = {}
    work = [entry]
    while work:
        a = work.pop()
        while im.in_code(a) and a not in body:
            body.add(a)
            x = im.word(a)
            kd = kind(x)
            if kd is None:
                a += 4
                continue
            body.add(a + 4)                      # delay slot
            if kd == 'b':
                work.append(branch_target(a, x))
                a += 8
            elif kd in ('jal', 'bal', 'jalr'):
                if kd == 'jal':
                    calls.add(jump_target(a, x))
                elif kd == 'bal':
                    calls.add(branch_target(a, x))
                a += 8
            elif kd == 'j':
                t = jump_target(a, x)
                if t not in entries and im.in_code(t):
                    work.append(t)
                break
            elif kd == 'jr':
                if rs(x) != 31:
                    tab = resolve_switch(im, entry, a)
                    switches[a] = tab
                    work.extend(tab)
                break
            if len(body) > 40000:
                raise RuntimeError('runaway function at %08x' % entry)
    return body, calls, switches


def plausible_entry(im, t):
    if not im.in_code(t):
        return False
    return is_prologue(im.word(t)) or (im.in_code(t - 8) and im.word(t - 8) == 0x03E00008)


def after_jump(im, t):
    """t starts a block that nothing falls into: the instruction pair before it is an unconditional jump."""
    if not im.in_code(t - 8):
        return False
    x = im.word(t - 8)
    return kind(x) in ('j', 'jr') or (op(x) == 4 and rs(x) == 0 and rt(x) == 0)


def discover(images):
    exe = images[0]
    modules = images[1:]
    for im in images:
        # function pointers in data, where a stack frame starts
        for x in im.words:
            for target_im in ([im] if im.module is not None else []) + [exe]:
                if target_im.in_code(x) and (is_prologue(target_im.word(x)) or
                                             (target_im.module is None and after_jump(target_im, x))):
                    target_im.entries.add(x)
    for im in images:
        # function addresses built in code (callbacks handed to the libraries: lui + addiu)
        for x in referenced_addresses(im, im.lo, im.hi):
            for target_im in ([im] if im.module is not None else []) + [exe]:
                if target_im.in_code(x) and (is_prologue(target_im.word(x)) or
                                             (target_im.module is None and after_jump(target_im, x))):
                    target_im.entries.add(x)
    for x in exe.words:
        # the executable's tables (the mode table at 0x8009EBCC) point into whichever module is loaded
        if OVL_BASE <= x < 0x80140000 and x % 4 == 0:
            for m in modules:
                if plausible_entry(m, x):
                    m.entries.add(x)
    for m in modules:
        # the module's own table of pointers at its start
        for x in m.words[1:64]:
            if m.in_code(x) and x % 4 == 0:
                m.entries.add(x)
    bodies = {}
    changed = True
    while changed:
        changed = False
        for im in images:
            for e in sorted(im.entries):
                if (im.name, e) in bodies:
                    continue
                body, calls, switches = traverse(im, e, im.entries, exe)
                bodies[(im.name, e)] = (body, switches)
                for t in calls:
                    if exe.in_code(t):
                        if t not in exe.entries:
                            exe.entries.add(t)
                            changed = True
                    elif im.module is not None and im.in_code(t):
                        if t not in im.entries:
                            im.entries.add(t)
                            changed = True
                    elif im.module is None and OVL_BASE <= t < 0x80140000:
                        for m in modules:
                            if plausible_entry(m, t) and t not in m.entries:
                                m.entries.add(t)
                                changed = True
    # final bodies with the complete entry set (jumps to entries are tail calls)
    final = {}
    for im in images:
        for e in sorted(im.entries):
            final[(im.name, e)] = traverse(im, e, im.entries, exe)
    return final


# ---------------------------------------------------------------- emission

class Ctx:
    def __init__(self, images, hle):
        self.images = images
        self.exe = images[0]
        self.hle = hle
        self.unresolved = []

    def call_expr(self, im, t):
        if t in self.hle:
            return 'hle_%s();' % self.hle[t]
        if self.exe.in_code(t) and t in self.exe.entries:
            return 'f_%08x();' % t
        if im.module is not None and im.in_code(t) and t in im.entries:
            return '%s();' % im.fname(t)
        return 'dispatch(0x%08xu);' % t

    def tail_expr(self, im, t):
        if t in self.hle:
            return 'hle_%s(); return;' % self.hle[t]
        if self.exe.in_code(t) and t in self.exe.entries:
            return 'cpu.link = _ret; TAIL f_%08x();' % t
        if im.module is not None and im.in_code(t) and t in im.entries:
            return 'cpu.link = _ret; TAIL %s();' % im.fname(t)
        return 'cpu.link = _ret; dispatch(0x%08xu); return;' % t


def delay_slots(im, body):
    return {a + 4 for a in body if kind(im.word(a)) is not None and (a + 4) in body}


def emit_function(ctx, im, entry, body, switches, out):
    slots = delay_slots(im, body)
    insns = sorted(a for a in body if a not in slots)
    labels = set()
    for a in insns:
        x = im.word(a)
        kd = kind(x)
        if kd == 'b' and branch_target(a, x) in body:
            labels.add(branch_target(a, x))
        elif kd == 'j':
            t = jump_target(a, x)
            if t in body:
                labels.add(t)
    for tab in switches.values():
        labels.update(tab)
    # a branch target that is also a delay slot is emitted after its branch (see below)
    start_index = len(out)
    out.append('void %s(void)\n{\n    const uint32_t _ret = cpu.link;\n' % im.fname(entry))
    if CHECK_SAVED:
        out.append('    SAVED_ENTER(0x%08xu);\n' % entry)
    if insns and insns[0] != entry:
        out.append('    goto L_%08x;\n' % entry)
        labels.add(entry)
    flows = False          # whether the previous emitted instruction falls through to the next address
    prev_next = None
    pending = []
    for a in insns:
        x = im.word(a)
        if flows and a != prev_next:
            out.append('    goto L_%08x;\n' % prev_next if prev_next in body else '    %s\n' % ctx.tail_expr(im, prev_next))
        if a in labels:
            out.append('L_%08x:;\n' % a)
        kd = kind(x)
        if kd is None:
            c = insn(a, x)
            if c:
                out.append('    %s\n' % c)
            flows, prev_next = True, a + 4
            if a + 4 not in body:
                out.append('    %s\n' % ctx.tail_expr(im, a + 4))
                flows = False
            continue
        dx = im.word(a + 4)
        if kind(dx) is not None:
            out.append('    illegal(0x%08xu, 0x%08xu); /* branch in a delay slot */\n' % (a + 4, dx))
        dc = insn(a + 4, dx) if kind(dx) is None else ''
        after = a + 8
        flows, prev_next = True, after
        if kd in ('b', 'bal'):
            t = branch_target(a, x)
            out.append('    { int c = %s;\n' % cond(x))
            if kd == 'bal':
                out.append('      cpu.r[31] = 0x%08xu;\n' % after)
            if dc:
                out.append('      %s\n' % dc)
            if kd == 'bal':
                out.append('      if (c) { cpu.link = 0x%08xu; %s } }\n' % (after, ctx.call_expr(im, t)))
            elif t in body:
                out.append('      if (c) goto L_%08x; }\n' % t)
            else:
                out.append('      if (c) { %s } }\n' % ctx.tail_expr(im, t))
        elif kd == 'jal':
            t = jump_target(a, x)
            if dc:
                out.append('    %s\n' % dc)
            out.append('    cpu.r[31] = cpu.link = 0x%08xu; %s\n' % (after, ctx.call_expr(im, t)))
        elif kd == 'jalr':
            out.append('    { uint32_t t = %s;\n' % R(rs(x)))
            if dc:
                out.append('      %s\n' % dc)
            out.append('      %s cpu.link = 0x%08xu; dispatch(t); }\n' % (W(rd(x), '0x%08xu' % after), after))
        elif kd == 'j':
            t = jump_target(a, x)
            if dc:
                out.append('    %s\n' % dc)
            out.append('    goto L_%08x;\n' % t if t in body else '    %s\n' % ctx.tail_expr(im, t))
            flows = False
        elif kd == 'jr':
            flows = False
            if rs(x) == 31:
                if dc:
                    out.append('    %s\n' % dc)
                out.append('    SAVED_LEAVE(); return;\n' if CHECK_SAVED else '    return;\n')
            else:
                out.append('    { uint32_t t = %s;\n' % R(rs(x)))
                if dc:
                    out.append('      %s\n' % dc)
                tab = switches.get(a)
                if tab:
                    out.append('      switch (t) {\n')
                    for tt in tab:
                        out.append('      case 0x%08xu: goto L_%08x;\n' % (tt, tt))
                    out.append('      }\n')
                else:
                    ctx.unresolved.append((im.name, a))
                out.append('      jump_register(t, _ret); return; }\n')
        if flows and after not in body:
            out.append('    %s\n' % ctx.tail_expr(im, after))
            flows = False
        # a branch target in a delay slot gets its own path: the slot's instruction, then on to a + 8
        if (a + 4) in labels:
            if flows:
                out.append('    goto L_%08x;\n' % after if after in body else '    %s\n' % ctx.tail_expr(im, after))
            out.append('L_%08x:;\n' % (a + 4))
            if dc:
                out.append('    %s\n' % dc)
            out.append('    goto L_%08x;\n' % after if after in body else '    %s\n' % ctx.tail_expr(im, after))
            labels.add(after)
            flows = False
    # a goto whose target never got its label (a target hidden in a delay slot): jump there through the dispatcher
    text = ''.join(out[start_index:])
    defined = set(re.findall(r'^L_([0-9a-f]{8}):', text, re.M))
    for t in sorted(set(re.findall(r'goto L_([0-9a-f]{8});', text)) - defined):
        out.append('L_%s:;\n    %s\n' % (t, ctx.tail_expr(im, int(t, 16))))
    out.append('}\n\n')
    return labels


# The drawing functions reject a polygon whose corners are all left of x = 0 or all right of x = 320. In stereo each
# eye's picture moves up to 10 pixels sideways, which would bare the polygons missing just outside: both tests are
# widened by stereo_margin (0 with the 3D slider down: the original tests).
CULL_LINE = re.compile(
    r'^(\s*cpu\.r\[\d+\] = \(uint32_t\)\(int32_t\)\(int16_t\)LH\(.*|\s*(\{ )?int c = \(int32_t\)cpu\.r\[\d+\] (>=|<) 0;'
    r'|\s*if \(c\) goto L_\w+; \}|L_\w+:;|\s*goto L_\w+;|.*< 320\);|\s*\{ int c = cpu\.r\[\d+\] [!=]= 0u;'
    r'|\s*cpu\.r\[1\] = \(uint32_t\)\(\(int32_t\)cpu\.r\[\d+\] < 0\);)$')


def movie_wait(text):
    """Overlay 6 (the movie player), 0x801154A8: strSync's loop waits for a flag the MDEC's DMA callback sets. Nothing
    in it touches an I/O port, where our runtime delivers that interrupt, so it ran to its 8-million-turn timeout:
    deliver it here."""
    label = 'L_801154a8:;\n'
    if text.count(label) != 1:
        sys.exit('movie_wait: the loop at 801154a8 was not found')
    return text.replace(label, label + '    { extern void io_interrupts(void); io_interrupts(); }\n')


def widen_context_culls(text):
    """The track's drawing functions (0x80058000-0x8006E000) cull to the drawing context's rectangle instead: x from
    +108 to +112 of the context in a0."""
    out, inside = [], False
    for line in text.split('\n'):
        m = re.match(r'void f_(\w{8})\(void\)', line)
        if m:
            inside = 0x80058000 <= int(m.group(1), 16) < 0x8006E000
        if inside:
            line = re.sub(r'(\(int16_t\)LH\(\(cpu\.r\[4\] \+ )(108|112)(u\)\))',
                          lambda k: k.group(0) + (' - ' if k.group(2) == '108' else ' + ') + '(uint32_t)stereo_margin', line)
        out.append(line)
    # those functions say the track is being drawn (gpu.c: widescreen only then)
    text, n = re.subn(r'(void f_(\w{8})\(void\)\n\{\n)((?:(?!\nvoid f_).)*?stereo_margin)',
                      lambda m: (m.group(1) + '    { extern int trackDrawn; trackDrawn = 1; }\n' + m.group(3))
                      if 0x80058000 <= int(m.group(2), 16) < 0x8006E000 else m.group(0), '\n'.join(out), flags=re.S)
    return text


def widen_culls(text, counts):
    lines = text.split('\n')
    cull = [i for i, l in enumerate(lines) if l.endswith('< 320);')]
    for n, i in enumerate(cull):
        if n and cull[n - 1] > i - 8:
            continue   # (the same group)
        a = i
        while CULL_LINE.match(lines[a - 1]):
            a -= 1
        b = i
        while CULL_LINE.match(lines[b + 1]):
            b += 1
        end = max(k for k in cull if k <= b)
        after = lines[i].lstrip().startswith('cpu.r[1]')   # (the assembly ones: right first, then left)
        left = 0
        for k in (range(end, b + 1) if after else range(a, end)):
            new = re.sub(r'(int c = \(int32_t\)cpu\.r\[\d+\] (?:>=|<)) 0;', r'\1 -stereo_margin;', lines[k])
            new = re.sub(r'(cpu\.r\[\d+\] <) 0\);$', r'\1 -stereo_margin);', new)
            left += new != lines[k]
            lines[k] = new
        right = sum(1 for k in cull if a <= k <= b)
        counts.append((left, right))
    for i in cull:
        lines[i] = lines[i].replace('< 320);', '< 320 + stereo_margin);')
    return '\n'.join(lines)


def main():
    culls = []
    images = load_images()
    read_seeds(images)
    final = discover(images)
    hle = {}
    path = os.path.join(DATA, 'hle.txt')
    if os.path.exists(path):
        for line in open(path):
            line = line.split('#')[0].split()
            if len(line) >= 2:
                hle[int(line[0], 16)] = line[1]
    ctx = Ctx(images, hle)
    os.makedirs(GEN, exist_ok=True)
    for f in os.listdir(GEN):
        if f.endswith('.c'):
            os.remove(os.path.join(GEN, f))
    decls = ['/* Generated by tools/lift.py. Do not edit. */\n#pragma once\n']
    total = 0
    for im in images:
        ents = sorted(im.entries)
        for e in ents:
            decls.append('void %s(void);\n' % im.fname(e))
        chunk = []
        part = 0
        for k, e in enumerate(ents):
            body, calls, switches = final[(im.name, e)]
            emit_function(ctx, im, e, body, switches, chunk)
            total += len(body)
            if len(chunk) > 60000 or k == len(ents) - 1:
                with open(os.path.join(GEN, '%s_%02d.c' % (im.name, part)), 'w') as f:
                    f.write('/* Generated by tools/lift.py from the user\'s disc. Do not edit. */\n'
                            '#include "cpu.h"\n#include "lifted.h"\n\n')
                    text = ''.join(chunk)
                    if im.name == 'exe':
                        text = widen_context_culls(widen_culls(text, culls) if part in (0, 3) else text)
                    if im.name == 'ovl_06' and 'L_801154a8:;' in text:
                        text = movie_wait(text)
                    if not CHECK_SAVED and '--plain' not in sys.argv:
                        text = localize(text)
                    f.write(text)
                chunk = []
                part += 1
        with open(os.path.join(GEN, '%s_table.c' % im.name), 'w') as f:
            f.write('#include "cpu.h"\n#include "lifted.h"\n\n')
            f.write('const GuestFn %s_table[] = {\n' % im.name)
            for e in ents:
                f.write('    {0x%08xu, %s},\n' % (e, im.fname(e)))
            f.write('};\nconst int %s_count = %d;\n' % (im.name, len(ents)))
        decls.append('extern const GuestFn %s_table[];\nextern const int %s_count;\n' % (im.name, im.name))
        print('%-7s %5d functions' % (im.name, len(ents)))
    for name in sorted(set(hle.values())):
        decls.append('void hle_%s(void);\n' % name)
    print('culls widened:', sorted(set(culls)), len(culls))
    with open(os.path.join(GEN, 'hle_table.c'), 'w') as f:
        f.write('#include "cpu.h"\n#include "lifted.h"\n\nstatic const GuestFn table[] = {\n')
        for a, name in sorted(hle.items()):
            f.write('    {0x%08xu, hle_%s},\n' % (a, name))
        f.write('};\n\nGuestFnPtr hle_lookup(uint32_t addr)\n{\n'
                '    int lo = 0, hi = (int)(sizeof(table) / sizeof(table[0])) - 1;\n'
                '    while (lo <= hi) {\n        int mid = (lo + hi) / 2;\n'
                '        if (table[mid].addr == addr) return table[mid].fn;\n'
                '        if (table[mid].addr < addr) lo = mid + 1; else hi = mid - 1;\n    }\n    return 0;\n}\n')
    with open(os.path.join(GEN, 'lifted.h'), 'w') as f:
        f.write(''.join(decls))
    rets = set()
    for im in images:
        for (name, e), (body, calls, switches) in final.items():
            if name != im.name:
                continue
            for a in body:
                if kind(im.word(a)) in ('jal', 'jalr', 'bal'):
                    rets.add(a + 8)
    with open(os.path.join(GEN, 'return_addresses.c'), 'w') as f:
        f.write('#include <stdint.h>\nconst uint32_t return_addresses[] = {\n')
        for a in sorted(rets):
            f.write('    0x%08xu,\n' % a)
        f.write('};\nconst int return_address_count = %d;\n' % len(rets))
    with open(os.path.join(GEN, 'unresolved_jr.txt'), 'w') as f:
        for name, a in ctx.unresolved:
            f.write('%s %08x\n' % (name, a))
    print('%d instructions lifted (with duplicates), %d unresolved register jumps' % (total, len(ctx.unresolved)))


if __name__ == '__main__':
    main()
