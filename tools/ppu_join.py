"""Joins translated basic blocks back into functions.

The lifter turns every basic block into a C function that names the next one in a variable and returns. That keeps
any block callable, but a compiler can't see past the end of one, and most blocks are only a few instructions. Here
the blocks between two function entries become one C function, in which branches are gotos.
"""
import re

JUMP = re.compile(r"\{ g_trampoline_fn = \(void\(\*\)\(void\*\)\)func_([0-9A-F]{8}); return; \}")
CIA = re.compile(r"ctx->cia = 0x([0-9a-f]{8})u; ")
LABEL = re.compile(r"\bloc_([0-9A-F]+)\b")
# Only these look at the address that the guest is at.
NEEDS_CIA = ("ps3_indirect_call", "lv2_syscall", "vsh_aot_spin")
# A store on the stack, or at an offset where the RSX's put pointer is not (see guest_access.h).
STORE_ELSEWHERE = re.compile(r"\bvm_write32\((?=ctx->gpr\[(?:1\] \+|\d+\] \+ (?!0x0,|0x40,)-?0x[0-9A-F]+,))")
# The lifter's copy of a register that the block restores at its end.
SAVED = re.compile(r"^uint64_t (_cs_\d+) = ")
INSTRUCTION_LIMIT = 6000


class Block:
    __slots__ = ("start", "end", "successors", "group")

    def __init__(self, start, end, successors):
        self.start, self.end, self.successors, self.group = start, end, successors, None


class Joiner:
    """blocks: {start: end}. successors: {start: branch targets}. calls: targets of calls. addressed: other blocks
    that may be reached through a pointer. tables: {address of a bctr: targets of its jump table}."""

    def __init__(self, blocks, successors, calls, addressed, tables):
        self.tables = {address: sorted(set(targets) & blocks.keys()) for address, targets in tables.items()}
        self.order = sorted(blocks)
        self.blocks = {start: Block(start, blocks[start], set(successors[start]) & blocks.keys())
                       for start in self.order}
        for block in self.blocks.values():
            block.successors.update(self.tables.get(block.end - 4, ()))
        reached = set().union(*(block.successors for block in self.blocks.values()))
        self.entries = (set(calls) | set(addressed) | (self.blocks.keys() - reached)) & self.blocks.keys()
        self._group(set(calls) & self.blocks.keys())

    def _group(self, functions):
        parent, size, end = [], [], 0

        def find(group):
            while parent[group] != group:
                parent[group] = parent[parent[group]]
                group = parent[group]
            return group

        for start in self.order:
            block = self.blocks[start]
            if not parent or start in functions or start > end or size[-1] > INSTRUCTION_LIMIT:
                parent.append(len(parent))
                size.append(0)
                end = 0
            block.group = len(parent) - 1
            size[-1] += (block.end - block.start) // 4
            end = max(block.end, end)
        # A branch into the middle of another function means that both are one. One to its start is a tail call.
        for start in self.order:
            block = self.blocks[start]
            for target in block.successors:
                here, there = find(block.group), find(self.blocks[target].group)
                if here == there or target in functions:
                    continue
                if size[here] + size[there] <= INSTRUCTION_LIMIT:
                    parent[max(here, there)] = min(here, there)
                    size[min(here, there)] = size[here] + size[there]
        self.groups = {}
        for start in self.order:
            block = self.blocks[start]
            block.group = find(block.group)
            self.groups.setdefault(block.group, []).append(start)
        for block in self.blocks.values():
            self.entries.update(target for target in block.successors if self.blocks[target].group != block.group)

    def function(self, members, body_of):
        """The C of one group. body_of(start) gives the lines of a block's C function."""
        inside, out, saved = set(members), [], set()
        entries = [start for start in members if start in self.entries]
        if not entries:
            return ""
        jumped = set(entries if len(entries) > 1 or entries[0] != members[0] else ())

        def jump(match):
            target = int(match[1], 16)
            if target in inside:
                jumped.add(target)
                return f"goto b_{match[1]};"
            return f"{{ ctx->tail = func_{match[1]}; return; }}"

        for index, start in enumerate(members):
            lines = body_of(start)
            following = f"goto b_{members[index + 1]:08X};" if index + 1 < len(members) else None
            text = []
            for line in lines:
                line = LABEL.sub(rf"loc_{start:08X}_\1", JUMP.sub(jump, line.strip()))
                if not line or line == "/* nop */;":
                    continue
                if copy := SAVED.match(line):
                    saved.add(copy[1])
                    line = line.removeprefix("uint64_t ")
                line = STORE_ELSEWHERE.sub("vm_write32_elsewhere(", line)
                address = CIA.match(line)
                if address and not any(name in line for name in NEEDS_CIA):
                    line = line[address.end():]
                if address and "ps3_indirect_call(ctx); return;" in line:
                    targets = [target for target in self.tables.get(int(address[1], 16), ()) if target in inside]
                    jumped.update(targets)
                    if targets:
                        cases = " ".join(f"case 0x{target:08x}u: goto b_{target:08X};" for target in targets)
                        line = f"switch ((uint32_t)ctx->ctr) {{ {cases} default: break; }} {line}"
                text.append(line)
            if text and text[-1] == following:
                text.pop()
            out.append((start, text))
        # No goto may enter the scope of a variable. The lifter's lines keep the others in braces of their own.
        variables = f"uint64_t {', '.join(sorted(saved))};\n" if saved else ""
        body = "\n".join("\n".join([f"b_{start:08X}: ;"] * (start in jumped) + text) for start, text in out)
        if len(entries) == 1:
            to_first = f"goto b_{entries[0]:08X};\n" if entries[0] != members[0] else ""
            return f"void func_{entries[0]:08X}(ppu_context* __restrict ctx) {{\n{variables}{to_first}{body}\n}}\n"
        cases = "\n".join(f"case 0x{entry:08x}u: goto b_{entry:08X};" for entry in entries[1:])
        first = f"goto b_{entries[0]:08X};\n" if entries[0] != members[0] else ""
        joined = (f"static __attribute__((noinline)) void joined_{members[0]:08X}(ppu_context* __restrict ctx, "
                  f"uint32_t entry) {{\n{variables}switch (entry) {{\n{cases}\ndefault: break;\n}}\n{first}{body}\n}}\n")
        return joined + "".join(f"void func_{entry:08X}(ppu_context* ctx) {{ joined_{members[0]:08X}(ctx, 0x{entry:08x}u); }}\n"
                                for entry in entries)
