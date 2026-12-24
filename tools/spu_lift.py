#!/usr/bin/env python3
"""Translate the SPU programs that VSH runs to C++.

Every program becomes one position-independent function. src/spu_core.cpp calls it in place of the
interpreter once the code in local store is exactly the code that was translated. The instruction
definitions come from src/spu_ops.h, so both ways of running a program compute the same results.
"""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import zlib

ROOT = Path(__file__).resolve().parents[1]
LOCAL_STORE = 0x40000

# SPU ELFs are found by looking for them. These files hold the ones that the shell runs.
ELF_FILES = ("vsh", "sys_audio", "libac3dec", "libjpgdec", "libpngdec", "lines", "earth")

# ELFs that are linked at 0 and loaded elsewhere: the plug-ins of the sound mixer. The mixer itself is not.
MOVABLE_ELFS = {("sys_audio", number) for number in (0, 1, 2, 4, 5)}

# Code that the firmware keeps without an ELF header: file, name, offset, size, the start of its hash, its
# usual address in local store, whether that changes from load to load, and where it is entered.
RAW = (
    ("libsre", "spurs_kernel", 0x20400, 0x880, "b615bf8de578f64d", 0x0, False, (0x818, 0x808, 0x290)),
    ("libsre", "spurs_service", 0x21580, 0x2200, "fbe18b5448c86bda", 0xa00, False, (0xa00,)),
    ("libsre", "spurs_taskset", 0x23780, 0x1e40, "c514efddd5d2a9a5", 0xa00, False, (0xa00,)),
    ("libsre", "spurs_jobchain", 0x2a280, 0x3e80, "28b95812d2966869", 0xa00, False, (0xa00,)),
    ("raf", "raf_job", 0x5f780, 0xc1c0, "27404af73bd311e3", 0x4c00, True, (0x4c00,)),
    ("earth", "apply_mask", 0x3c000, 0x370, "f89c72a523217ee1", 0x4c00, True, (0x4c00,)),
    ("earth", "dxt1", 0x3c370, 0x4380, "0fe347f0be880968", 0x4c00, True, (0x4c00,)),
    ("earth", "dxt1_lum", 0x406f0, 0x3eb0, "20801a070f3559bc", 0x4c00, True, (0x4c00,)),
    ("earth", "dxt3", 0x445a0, 0x4540, "161058ca809704ff", 0x4c00, True, (0x4c00,)),
    ("earth", "dxt5", 0x48ae0, 0x4660, "14e19fad8ae519d9", 0x4c00, True, (0x4c00,)),
    ("earth", "dxt_done", 0x4d140, 0x210, "799a904c3a9f22e7", 0x4c00, True, (0x4c00,)),
    ("earth", "lzfed_raw", 0x4d350, 0x660, "5fc0e7369549704e", 0x4c00, True, (0x4c00,)),
    ("earth", "mipmap", 0x4d9b0, 0x540, "947f326e0eed4ba9", 0x4c00, True, (0x4c00,)),
    ("earth", "proctest", 0x4def0, 0x170, "fe648209867dd156", 0x4c00, True, (0x4c00,)),
    ("earth", "raw_copy", 0x4e060, 0x320, "93376b9772a50bee", 0x4c00, True, (0x4c00,)),
    ("earth", "event_job", 0x4e380, 0xb0, "7432286a328cdc5d", 0x4c00, True, (0x4c00,)),
)


class Instructions:
    """The decoding table and the operand lists, read from src/spu_ops.h."""

    def __init__(self):
        text = (ROOT / "src" / "spu_ops.h").read_text()
        table = text[text.index("#define SPU_OPCODES(X)"):text.index("#define SPU_PURE(X)")]
        self.table = [None] * 2048
        for name, form, bits, value in re.findall(r"X\((\w+), (\w+), (\d+), (0x\w+)\)", table):
            bits, value = int(bits), int(value, 16)
            for i in range(1 << (11 - bits)):
                self.table[(value << (11 - bits)) + i] = (name, form)
        pure = text[text.index("#define SPU_PURE(X)"):text.index("namespace spu {")]
        self.pure = {name: "" if takes == "none" else takes for name, takes in re.findall(r"X\((\w+), (\w+)\)", pure)}


def signed(value, bits):
    return value - (1 << bits) if value >> (bits - 1) & 1 else value


class Instruction:
    __slots__ = ("word", "name", "form", "t", "a", "b", "c", "imm", "flags")

    def __init__(self, table, word, address):
        self.word = word
        # A zero word is a stop as well, but it is padding or data here.
        self.name, self.form = (table[word >> 21] if word else None) or (None, None)
        self.t, self.a, self.b, self.c = word & 127, word >> 7 & 127, word >> 14 & 127, 0
        self.flags = word >> 18 & 3
        i16 = word >> 7 & 0xffff
        if self.form == "rrr":
            self.c, self.t = word & 127, word >> 21 & 127
        self.imm = {
            "i18": word >> 7 & 0x3ffff, "rel": address + signed(i16, 16) * 4, "abs": i16 * 4,
            "i16": signed(i16, 16), "i10": signed(word >> 14 & 0x3ff, 10), "i8": word >> 14 & 0xff,
            "i7": word >> 14 & 0x7f,
        }.get(self.form, 0)


CONDITIONAL = {"brz": "{t}[3] == 0", "brnz": "{t}[3] != 0", "brhz": "({t}[3] & 0xffff) == 0",
               "brhnz": "({t}[3] & 0xffff) != 0"}
INDIRECT = {"bi": "true", "biz": "{t}[3] == 0", "binz": "{t}[3] != 0", "bihz": "({t}[3] & 0xffff) == 0",
            "bihnz": "({t}[3] & 0xffff) != 0"}
HALTS = {"heq": "{a}[3] == {b}[3]", "heqi": "{a}[3] == {i}u",
         "hgt": "static_cast<int32_t>({a}[3]) > static_cast<int32_t>({b}[3])",
         "hgti": "static_cast<int32_t>({a}[3]) > {s}", "hlgt": "{a}[3] > {b}[3]", "hlgti": "{a}[3] > {i}u"}
LOADS = {"lqa", "lqd", "lqx"}
STORES = {"stqa", "stqd", "stqx"}
# Left to the interpreter: rare, and they change more than registers.
REMOTE = {"stop", "iret", "bisled"}


class Program:
    def __init__(self, isa, name, origin, image, link, entries, movable, data=()):
        self.isa, self.name, self.origin = isa, name, origin
        self.image, self.link, self.movable = image, link, movable
        # Leaders start a block. A side entry leads into the middle of one, and gets a copy of the rest of it.
        self.code, self.leaders, self.sides = {}, set(), set()
        for entry in entries:
            if not self.explore(entry, True):
                raise SystemExit(f"{name}: no code at the entry 0x{entry:x}")
        # Function addresses, in instructions and in data.
        while True:
            known = len(self.code)
            guesses = [i.imm for i in self.code.values() if i.name == "ila"] if data or not movable else []
            for block in () if movable else data:  # small numbers look like addresses in a program linked at 0
                guesses += struct.unpack(f">{len(block) // 4}I", block[:len(block) // 4 * 4])
            for guess in guesses:
                if guess % 4 == 0 and link <= guess < link + len(image) and guess not in self.leaders:
                    self.explore(guess)
            if len(self.code) == known:
                break

    def at(self, address):
        if address % 4 or not self.link <= address <= self.link + len(self.image) - 4:
            return None
        word = struct.unpack_from(">I", self.image, address - self.link)[0]
        return Instruction(self.isa.table, word, address)

    def explore(self, start, certain=False):
        """Follow both sides of every branch. Keeps nothing when that runs into something else than code,
        unless the start is certain: such code stops at a call that never returns."""
        code, leaders, pending, tables, sides = {}, {start}, [start], [], []
        while pending:
            address = pending.pop()
            while address not in code and address not in self.code:
                op = self.at(address)
                if op is None or op.name is None:
                    if certain and address != start:
                        break
                    return False
                code[address] = op
                name = op.name
                if name in ("br", "brsl", *CONDITIONAL):
                    if self.at(op.imm):  # else it leads to code that is loaded separately
                        leaders.add(op.imm)
                        pending.append(op.imm)
                # Loaded code can replace this program after a DMA command, which is channel 21.
                if name in ("brsl", "bisl", "stop", "bisled") or name == "wrch" and op.a == 21:
                    leaders.add(address + 4)
                if name in INDIRECT and op.a and self.skips(address, code):
                    leaders.add(address + 4)
                    pending.append(address + 4)
                elif name == "bi" and op.a:
                    tables.append(address + 4)
                    unrolled = self.unrolled(address, code)
                    if unrolled:
                        pending.append(unrolled)
                        sides.append(unrolled)
                if name in ("br", "bi", "iret"):
                    break
                address += 4
                if name in ("brsl", "bisl", "stop") and (self.at(address) is None or self.at(address).name is None):
                    break  # it does not return
        self.code.update(code)
        self.leaders |= {l for l in leaders if l in self.code}
        for table in tables:
            self.explore_table(table)
        for side in sides:
            while side in self.code and self.code[side].form not in ("rel", "abs") and side not in self.leaders:
                self.sides.add(side)
                side += 4
        return True

    def skips(self, address, code):
        """Whether an indirect branch only goes to the next instruction, which switches interrupts on or off:
        brsl r, next; ai r, r, 8; bi r."""
        add, link = code.get(address - 4), code.get(address - 8)
        register = code[address].a
        return bool(add and link and add.name == "ai" and add.t == add.a == register and add.imm == 8
                    and link.name == "brsl" and link.t == register and link.imm == address - 4)

    def unrolled(self, address, code):
        """Where a branch into an unrolled loop starts to count: brsl r, next; ... ai r, r, distance; ... bi r."""
        register, distance = code[address].a, 0
        for at in range(address - 4, address - 64, -4):
            op = code.get(at)
            if not op:
                return None
            if op.name == "brsl" and op.t == register:
                target = at + 4 + distance
                return target if op.imm == at + 4 and distance and self.at(target) and self.at(target).name else None
            if op.name == "ai" and op.t == op.a == register:
                distance += op.imm
        return None

    def explore_table(self, table):
        """A switch in position-independent code has its table behind the branch, with offsets from the table."""
        address, end = table, self.link + len(self.image)
        while address < end - 3:
            target = table + signed(struct.unpack_from(">I", self.image, address - self.link)[0], 32)
            if target % 4 or not self.link <= target < self.link + len(self.image) or target == table \
                    or target not in self.leaders and not self.explore(target):
                break
            if target > table:
                end = min(end, target)
            address += 4

    def ranges(self):
        out = []
        for address in sorted(self.code):
            if out and out[-1][1] == address:
                out[-1][1] += 4
            else:
                out.append([address, address + 4])
        return out

    def traces(self):
        """Straight runs from every leader to the next one, or to an unconditional branch."""
        for leader in sorted(self.leaders | self.sides):
            address, trace = leader, []
            while True:
                op = self.code[address]
                trace.append((address, op))
                address += 4
                if op.name in ("br", "brsl", "bi", "bisl", "iret", "stop", "bisled") or address not in self.code \
                        or address in self.leaders:
                    break
            yield leader, trace


class Emitter:
    """Writes one trace. Registers are values from their first use on, and go back at every way out."""

    def __init__(self, program, out):
        self.program, self.out = program, out

    def line(self, text, depth=2):
        self.out.append("    " * depth + text)

    def address(self, address):
        offset = address - self.program.link & 0xffffffff
        return f"base + 0x{offset:x}u" if self.program.movable else f"0x{address & (LOCAL_STORE - 4):x}u"

    def trace(self, leader, trace):
        last_address, last = trace[-1]
        self.loop = last.name in CONDITIONAL and last.imm == leader
        self.values, self.kinds, self.dirty, self.count = {}, {}, set(), 0
        self.line(f"L{leader:x}: {{", 1)
        self.depth = 2
        if self.loop:
            reads, writes = set(), set()
            for _, op in trace:
                for register in self.sources(op):
                    reads.add(register)
                target = self.target(op)
                if target is not None:
                    writes.add(target)
            self.carried = {}
            for register in sorted(reads | writes):
                self.line(f"{'U32' if register in writes else 'const U32'} m{register} = s.r[{register}].w;")
                self.values[register] = f"m{register}"
                if register in writes:
                    self.carried[register] = f"m{register}"
            self.dirty = set(writes)
            self.line("for (;;) {")
            self.depth = 3
        ended = False
        for address, op in trace:
            ended = self.instruction(leader, address, op)
        if not ended:
            self.go(last_address + 4)
        if self.loop:
            self.line("}")
        self.line("}", 1)

    def sources(self, op):
        name = op.name
        takes = self.program.isa.pure.get(name)
        if takes is not None:
            return [getattr(op, k) for k in takes if k in "abct"]
        out = []
        if name in LOADS | STORES and op.form in ("i10", "i7"):
            out.append(op.a)
            if op.form == "i7":
                out.append(op.b)
        if name in STORES or name in CONDITIONAL or name == "wrch" or (name in INDIRECT and name != "bi"):
            out.append(op.t)
        if name in INDIRECT or name == "bisl":
            out.append(op.a)
        if name in HALTS:
            out.append(op.a)
            if op.form == "i7":
                out.append(op.b)
        return out

    def target(self, op):
        if op.name in self.program.isa.pure or op.name in LOADS or op.name in ("rdch", "rchcnt", "brsl", "bisl"):
            return op.t
        return None

    def read(self, register):
        if register not in self.values:
            self.line(f"const U32 r{register} = s.r[{register}].w;", self.depth)
            self.values[register] = f"r{register}"
        return self.values[register]

    def write(self, register, expression, kind=None):
        name = f"v{self.count}"
        self.count += 1
        self.line(f"const U32 {name} = {expression};", self.depth)
        self.values[register] = name
        self.kinds[name] = kind
        self.dirty.add(register)

    def flush(self, depth):
        for register in sorted(self.dirty):
            self.line(f"s.r[{register}].w = {self.values[register]};", depth)

    def go(self, address, depth=None, flush=True, backward=False):
        depth = depth or self.depth
        if flush:
            self.flush(depth)
        if address in self.program.leaders:
            if backward:
                self.line(f"if (s.attention()) {{ s.pc = {self.address(address)}; return again; }}", depth)
            self.line(f"goto L{address:x};", depth)
        else:
            self.line(f"s.pc = {self.address(address)};", depth)
            self.line("return again;", depth)

    def leave(self, address, depth, how):
        self.flush(depth)
        self.line(f"s.pc = {self.address(address)};", depth)
        self.line(f"return {how};", depth)

    def instruction(self, leader, address, op):
        """Returns whether the trace ends here."""
        name, d = op.name, self.depth
        takes = self.program.isa.pure.get(name)
        unsigned = op.imm & 0xffffffff
        if name == "nop":
            return False
        if takes is not None:
            if name == "shufb":
                a, b, c = self.read(op.a), self.read(op.b), self.read(op.c)
                insert = self.kinds.get(c) == "insert"
                self.write(op.t, f"insert({a}, {b}, {c})" if insert else f"op_shufb({a}, {b}, {c})")
                return False
            arguments = [str(op.imm) if k == "i" else self.read(getattr(op, k)) for k in takes]
            self.write(op.t, f"op_{name}({', '.join(arguments)})",
                       "insert" if re.fullmatch(r"c[bhwd][dx]", name) else None)
            return False
        if name in LOADS or name in STORES:
            if op.form == "abs":
                where = f"0x{op.imm & 0x3fff0:x}u"
            elif op.form == "rel":
                where = self.address(op.imm & ~15) if not self.program.movable \
                    else f"({self.address(op.imm)}) & 0x3fff0u"
            elif op.form == "i10":
                where = f"({self.read(op.a)}[3] + 0x{unsigned * 16 & 0xffffffff:x}u) & 0x3fff0u"
            else:
                where = f"({self.read(op.a)}[3] + {self.read(op.b)}[3]) & 0x3fff0u"
            if name in LOADS:
                self.write(op.t, f"load_quad(s.local_store + ({where}))")
            else:
                self.line(f"store_quad(s.local_store + ({where}), {self.read(op.t)});", d)
            return False
        if name in ("rdch", "rchcnt", "wrch"):
            value = self.read(op.t) if name == "wrch" else None
            self.line(f"s.pc = {self.address(address)};", d)
            if name == "wrch":
                self.line(f"s.write_channel({op.a}, {value}[3]);", d)
            else:
                self.write(op.t, f"U32{{0, 0, 0, s.{'read_channel' if name == 'rdch' else 'channel_count'}({op.a})}}")
            # A stop can interrupt the operation. The instruction then runs again later.
            self.line("if (s.attention()) [[unlikely]] {", d)
            self.flush(d + 1)
            self.line(f"if (!s.stop_requested()) s.pc = {self.address(address + 4)};", d + 1)
            self.line("return again;", d + 1)
            self.line("}", d)
            return False
        if name in HALTS:
            values = {"a": self.read(op.a), "b": self.read(op.b) if op.form == "i7" else "", "i": unsigned, "s": op.imm}
            self.line(f"if ({HALTS[name].format(**values)}) [[unlikely]] {{", d)
            self.leave(address, d + 1, "interpret")
            self.line("}", d)
            return False
        # Interrupts are off while translated code runs, so only turning them on needs the interpreter.
        if name in REMOTE or (name in INDIRECT or name == "bisl") and op.flags & 1:
            self.leave(address, d, "interpret")
            return True
        if name in CONDITIONAL:
            condition = CONDITIONAL[name].format(t=self.read(op.t))
            if self.loop and op is self.ends[leader]:
                self.line(f"if ({condition}) {{", d)
                for register, variable in self.carried.items():
                    if self.values[register] != variable:
                        self.line(f"const U32 n{register} = {self.values[register]};", d + 1)
                changed = [r for r, v in self.carried.items() if self.values[r] != v]
                for register in changed:
                    self.line(f"m{register} = n{register};", d + 1)
                self.line("if (!s.attention()) [[likely]]", d + 1)
                self.line("continue;", d + 2)
                for register in sorted(self.dirty):
                    self.line(f"s.r[{register}].w = m{register};", d + 1)
                self.line(f"s.pc = {self.address(leader)};", d + 1)
                self.line("return again;", d + 1)
                self.line("}", d)
                self.go(address + 4)
                return True
            self.line(f"if ({condition}) {{", d)
            self.go(op.imm, d + 1, backward=op.imm <= address)
            self.line("}", d)
            return False
        if name == "br":
            self.go(op.imm, backward=op.imm <= address)
            return True
        if name == "brsl":
            self.write(op.t, f"U32{{0, 0, 0, {self.address(address + 4)}}}")
            self.go(op.imm, backward=True)
            return True
        if name in INDIRECT or name == "bisl":
            where = self.read(op.a)
            condition = INDIRECT.get(name, "true")
            if condition != "true":
                condition = condition.format(t=self.read(op.t))
            if name == "bisl":
                self.write(op.t, f"U32{{0, 0, 0, {self.address(address + 4)}}}")
            self.line(f"if ({condition}) {{" if condition != "true" else "{", d)
            self.flush(d + 1)
            self.line(f"pc = {where}[3];", d + 1)
            self.line("goto indirect;", d + 1)
            self.line("}", d)
            return condition == "true"
        raise SystemExit(f"{self.program.name}: cannot translate {name} at 0x{address:x}")


def emit(program):
    ident = program.name
    ranges = program.ranges()
    first, last = ranges[0][0], ranges[-1][1]
    out = [f"/* Generated by tools/spu_lift.py from {program.origin}. */", '#include "spu_native.h"', '#include "spu_ops.h"', "",
           "using namespace spu;", "", "namespace {", ""]
    words = [int.from_bytes(program.code[a].word.to_bytes(4, "big"), "little") for a in sorted(program.code)]
    out.append("const uint32_t code[] = {")
    for i in range(0, len(words), 8):
        out.append("    " + " ".join(f"0x{w:08x}," for w in words[i:i + 8]))
    out += ["};", "const SpuNative::Range ranges[] = {"]
    out += [f"    {{0x{a - program.link:x}, 0x{b - a:x}}}," for a, b in ranges]
    out += ["};", "const uint32_t leaders[] = {"]
    leaders = sorted(program.leaders | program.sides)
    for i in range(0, len(leaders), 12):
        out.append("    " + " ".join(f"0x{a - program.link:x}," for a in leaders[i:i + 12]))
    out += ["};", "", f"SpuNative::Next run(SpuCore &s, {'const uint32_t base' if program.movable else 'uint32_t'})", "{",
            "    constexpr auto again = SpuNative::again, interpret = SpuNative::interpret;", "    uint32_t pc = s.pc;",
            "indirect:", "    pc &= 0x3fffcu;", "    if (s.attention()) [[unlikely]] {", "        s.pc = pc;", "        return again;",
            "    }", f"    switch (pc - {'base' if program.movable else hex(program.link) + 'u'}) {{"]
    out += [f"    case 0x{a - program.link:x}: goto L{a:x};" for a in leaders]
    out += ["    default: s.pc = pc; return again;", "    }", ""]
    emitter = Emitter(program, out)
    traces = list(program.traces())
    emitter.ends = {leader: trace[-1][1] for leader, trace in traces}
    start = len(out)
    for leader, trace in traces:
        emitter.trace(leader, trace)
    # The registers are variables of run(), so the compiler sees which ones are still needed. They go back to the
    # SpuCore on the way out only: nothing that is called looks at them.
    body = "\n".join(out[start:])
    used = sorted({int(n) for n in re.findall(r"\bs\.r\[(\d+)\]\.w", body)})
    changed = sorted({int(n) for n in re.findall(r"\bs\.r\[(\d+)\]\.w = ", body)})
    body = re.sub(r"\bs\.r\[(\d+)\]\.w", r"g\1", body)
    body = re.sub(r"\breturn (again|interpret);", r"goto leave_\1;", body)
    out[start:] = [body]
    for how in ("again", "interpret"):
        out += [f"leave_{how}:", *(f"    s.r[{n}].w = g{n};" for n in changed), f"    return {how};"]
    at = out.index("indirect:")
    out[at:at] = [f"    U32 g{n} = s.r[{n}].w;" for n in used]
    for i in range(at, start + len(used)):
        out[i] = re.sub(r"\breturn again;", "goto leave_again;", out[i])
    out += ["}", "", "}", "",
            f"extern const SpuNative spu_{ident} = {{\"{ident}\", 0x{program.link:x}, 0x{last - program.link:x}, "
            f"{'true' if program.movable else 'false'},", "    code, ranges, std::size(ranges), leaders, std::size(leaders), run};", ""]
    return "\n".join(out)


def spu_elfs(data):
    at = -1
    while (at := data.find(b"\x7fELF\x01\x02\x01", at + 1)) >= 0:
        if struct.unpack_from(">H", data, at + 18)[0] != 23:
            continue
        entry, headers = struct.unpack_from(">II", data, at + 24)
        count = struct.unpack_from(">H", data, at + 44)[0]
        segments = [struct.unpack_from(">8I", data, at + headers + 32 * i) for i in range(count)]
        loads = [(s[2], data[at + s[1]:at + s[1] + s[4]], s[6]) for s in segments if s[0] == 1 and s[4]]
        yield at, entry, loads


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path, help="decrypted modules (.elf) and qgl resources (.qrc)")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--all", action="store_true", help="translate every SPU ELF in the given files")
    args = parser.parse_args()
    isa = Instructions()
    files = {}
    for path in args.files:
        data = path.read_bytes()
        files[path.stem] = zlib.decompress(data[8:]) if data[:4] == b"QRCC" else data

    programs, seen = [], set()
    for stem, data in files.items():
        if stem not in ELF_FILES and not args.all:
            continue
        for number, (at, entry, loads) in enumerate(spu_elfs(data)):
            text = [l for l in loads if l[2] & 1]
            digest = hashlib.sha256(b"".join(l[1] for l in loads)).hexdigest()
            if digest in seen or not text:
                continue
            seen.add(digest)
            if len(text) != 1:
                print(f"{stem} at 0x{at:x}: skipped, it has overlays")
                continue
            programs.append(Program(isa, f"{re.sub(chr(92) + 'W', '_', stem)}_{number}", f"{stem} at 0x{at:x}", text[0][1],
                                    text[0][0], [entry], (stem, number) in MOVABLE_ELFS, [l[1] for l in loads]))
    for stem, name, offset, size, digest, link, movable, entries in RAW:
        if stem not in files:
            continue
        image = files[stem][offset:offset + size]
        if hashlib.sha256(image).hexdigest()[:16] != digest:
            raise SystemExit(f"{stem}: {name} is not the code of firmware 4.93")
        programs.append(Program(isa, name, f"{stem} at 0x{offset:x}", image, link, entries, movable,
                                () if movable else [image]))

    args.output.mkdir(parents=True, exist_ok=True)
    wanted = {}
    for program in programs:
        wanted[f"spu_{program.name}.cpp"] = emit(program)
        print(f"{program.name}: {len(program.code)} instructions, {len(program.leaders)} blocks")
    names = [p.name for p in programs]
    wanted["spu_programs.cpp"] = "\n".join([
        "/* Generated by tools/spu_lift.py. */", '#include "spu_native.h"', "",
        *(f"extern const SpuNative spu_{n};" for n in names), "",
        "const SpuNative *const spu_native_programs[] = {", *(f"    &spu_{n}," for n in names), "    nullptr,", "};", ""])
    for old in args.output.glob("spu_*.cpp"):
        if old.name not in wanted:
            old.unlink()
    for name, text in wanted.items():
        path = args.output / name
        if not path.exists() or path.read_text() != text:
            path.write_text(text)


if __name__ == "__main__":
    main()
