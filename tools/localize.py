"""Keep the guest's registers in C locals inside each lifted function (called by lift.py on the text it made).

The lifted statements work on cpu.r[], a global: the compiler must store and reload it around every guest memory
access. Here each function gets locals (r_1, lo_, ...) and cpu.r[] is brought up to date only where somebody else looks:
before a call, a tail call or a return (the registers that may have changed), and read again after a call (the ones
still needed). r29 stays in cpu.r[]: a callback run from an I/O access puts its stack below it."""
import re

REG = re.compile(r'\bcpu\.(?:r\[(\d+)\]|(lo|hi)\b)')
WRITE = re.compile(r'\bcpu\.(?:r\[(\d+)\]|(lo|hi)) = ')
CALL = re.compile(r'(?:TAIL )?\b(?:f_[0-9a-f]{8}|o\d\d_[0-9a-f]{8}|hle_\w+|dispatch|jump_register|illegal)\(')
GOTO = re.compile(r'goto L_([0-9a-f]{8});')
LABEL = re.compile(r'^L_([0-9a-f]{8}):;')
KEEP = 29


def num(m):
    return int(m.group(1)) if m.group(1) else (32 if m.group(2) == 'lo' else 33)


def name(i):
    return 'r_%d' % i if i < 32 else ('lo_', 'hi_')[i - 32]


def field(i):
    return 'cpu.r[%d]' % i if i < 32 else ('cpu.lo', 'cpu.hi')[i - 32]


def mask(nums):
    v = 0
    for n in nums:
        if n not in (0, KEEP):
            v |= 1 << n
    return v


def regs(m):
    return [i for i in range(34) if m >> i & 1]


def spill(m):
    return ''.join('%s = %s; ' % (field(i), name(i)) for i in regs(m))


def reload(m):
    return ''.join(' %s = %s;' % (name(i), field(i)) for i in regs(m))


def rename(s):
    return REG.sub(lambda m: m.group(0) if num(m) in (0, KEEP) else name(num(m)), s)


def function(text):
    lines = text.split('\n')
    # lines[0] 'void f(void)', [1] '{', [2] '    const uint32_t _ret = cpu.link;'
    end = len(lines) - 1
    while lines[end] != '}':
        end -= 1
    body = lines[3:end]
    n = len(body)
    labels = {}
    for i, l in enumerate(body):
        m = LABEL.match(l)
        if m:
            labels[m.group(1)] = i
    reads, writes, succ, kinds, cut = [0] * n, [0] * n, [None] * n, [''] * n, [0] * n
    for i, l in enumerate(body):
        call = CALL.search(l)
        head = l[:call.start()] if call else l
        if call and WRITE.search(l[call.start():]):
            raise ValueError('a write after a call: ' + l)
        w = mask(num(m) for m in WRITE.finditer(head))
        r = mask(num(m) for m in REG.finditer(WRITE.sub('', head)))
        if call and mask(num(m) for m in REG.finditer(l[call.start():])):
            raise ValueError('a register in a call: ' + l)
        if 'mips_div' in l:
            w |= 3 << 32
        reads[i], writes[i] = r, w
        conditional = 'if (c) {' in l
        leaves = 'return;' in l or 'TAIL ' in l
        goto = GOTO.search(l)
        if call:
            kinds[i], cut[i] = ('exit' if leaves else 'call'), call.start()
        elif leaves:
            kinds[i], cut[i] = 'exit', l.index('return;')
        s = []
        if goto:
            s.append(labels[goto.group(1)])
            if 'if (c)' in l or l.lstrip().startswith('case '):
                s.append(i + 1)
        elif not leaves or conditional:
            s.append(i + 1)
        if conditional:
            kinds[i] = 'c' + kinds[i]
            if w:
                raise ValueError('a write in a conditional call: ' + l)
        succ[i] = [x for x in s if x < n]
        if any(x >= n for x in s) and l.strip() not in ('}',):
            raise ValueError('runs off the end: ' + l)
    dirty = [0] * n            # registers that may differ from cpu.r[] before each line
    work = list(range(n))[::-1]
    while work:
        i = work.pop()
        out = 0 if kinds[i] == 'call' else dirty[i] | writes[i]
        for s in succ[i]:
            if out & ~dirty[s]:
                dirty[s] |= out
                work.append(s)
    pred = [[] for _ in range(n)]
    for i in range(n):
        for s in succ[i]:
            pred[s].append(i)
    live = [0] * n             # locals needed before each line
    work = list(range(n))
    while work:
        i = work.pop()
        out = 0
        for s in succ[i]:
            out |= live[s]
        k = kinds[i]
        if k in ('call', 'exit'):
            need = reads[i] | (dirty[i] & ~writes[i])
        elif k in ('ccall', 'cexit'):
            need = reads[i] | dirty[i] | out
        else:
            need = reads[i] | (out & ~writes[i])
        if need != live[i]:
            live[i] = need
            work.extend(pred[i])
    used = 0
    out_lines = []
    for i, l in enumerate(body):
        used |= reads[i] | writes[i] | live[i]
        k = kinds[i]
        if not k:
            l = rename(l)
            if 'mips_div' in l:
                l += ' lo_ = cpu.lo; hi_ = cpu.hi;'
        else:
            d = dirty[i] | writes[i]
            tail = l[cut[i]:]
            if k in ('call', 'ccall'):
                after = 0
                for s in succ[i]:
                    after |= live[s]
                e = tail.index(';') + 1
                tail = tail[:e] + reload(after) + tail[e:]
            l = rename(l[:cut[i]]) + spill(d) + tail
        out_lines.append(l)
    first = []
    if used:
        first.append('    uint32_t %s;' % ', '.join(name(i) for i in regs(used)))
    if n and live[0]:
        first.append('   ' + reload(live[0]))
    return '\n'.join(lines[:3] + first + out_lines + lines[end:])


def localize(text):
    """every function of a generated file's body"""
    parts = re.split(r'(?m)^(?=void \w+\(void\)\n\{)', text)
    return ''.join(function(p) if p.startswith('void ') else p for p in parts)
