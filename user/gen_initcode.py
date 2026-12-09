#!/usr/bin/env python3
"""
user/gen_initcode.py

Generates user/initcode.c: the embedded RV64I U-mode test program that the
kernel runs to exercise ecall, SYS_fork, Copy-on-Write store page faults,
SYS_write, SYS_wait (with a CoW-protected status pointer), and SYS_exit.

The script is self-verifying, because this machine may not have a RISC-V
toolchain to assemble or disassemble with:
  1. A tiny two-pass assembler encodes each instruction.
  2. A separately written decoder disassembles every emitted word and must
     reproduce the exact source instruction.
  3. A minimal RV64I interpreter executes the image with syscall emulation
     (fork duplicates memory, which is exactly what CoW must look like to
     user space) and checks the expected output and exit status.
The generated C file is only written if all three checks pass.

Usage:  python3 user/gen_initcode.py      (rewrites user/initcode.c)
"""

import os
import struct
import sys

# Syscall numbers (must match include/syscall.h)
SYS_FORK, SYS_EXIT, SYS_WAIT, SYS_WRITE = 1, 2, 3, 4

REG = {"zero": 0, "t0": 5, "t1": 6, "t2": 7, "a0": 10, "a1": 11, "a2": 12, "a7": 17}
REGNAME = {v: k for k, v in REG.items()}

ORIG_VALUE = 0x123     # value of the shared word before fork
CHILD_VALUE = 0x7AD    # value the child stores (must never be seen by parent)
MSG_CHILD = b"[user] child CoW write complete\n"
MSG_PARENT = b"[user] init CoW fork & wait verified in U-mode\n"

# ---------------------------------------------------------------------------
# Program source: (label | None, mnemonic, operands...)
# Data symbols (SHARED, STATUS, MSG_*) are resolved after code layout.
# ---------------------------------------------------------------------------
PROGRAM = [
    ("_start",      "addi", "a7", "zero", SYS_FORK),
    (None,          "ecall"),
    (None,          "bne",  "a0", "zero", "parent"),
    # ---- child (fork returned 0) ----
    ("child",       "addi", "t0", "zero", "SHARED"),
    (None,          "addi", "t1", "zero", CHILD_VALUE),
    (None,          "sw",   "t1", 0, "t0"),            # CoW store page fault
    (None,          "lw",   "t2", 0, "t0"),
    (None,          "bne",  "t2", "t1", "child_fail"),
    (None,          "addi", "a0", "zero", 1),
    (None,          "addi", "a1", "zero", "MSG_CHILD"),
    (None,          "addi", "a2", "zero", "MSG_CHILD_LEN"),
    (None,          "addi", "a7", "zero", SYS_WRITE),
    (None,          "ecall"),
    (None,          "addi", "a0", "zero", 0),
    (None,          "addi", "a7", "zero", SYS_EXIT),
    (None,          "ecall"),                          # exit(0)
    ("child_fail",  "addi", "a0", "zero", 3),
    (None,          "addi", "a7", "zero", SYS_EXIT),
    (None,          "ecall"),                          # exit(3)
    # ---- parent (fork returned child pid > 0) ----
    ("parent",      "addi", "a0", "zero", "STATUS"),
    (None,          "addi", "a7", "zero", SYS_WAIT),
    (None,          "ecall"),                          # wait(&status): kernel copyout hits CoW
    (None,          "bge",  "zero", "a0", "parent_fail"),  # pid <= 0 -> fail
    (None,          "addi", "t0", "zero", "STATUS"),
    (None,          "lw",   "t1", 0, "t0"),
    (None,          "bne",  "t1", "zero", "parent_fail"),  # child status must be 0
    (None,          "addi", "t0", "zero", "SHARED"),
    (None,          "lw",   "t1", 0, "t0"),
    (None,          "addi", "t2", "zero", ORIG_VALUE),
    (None,          "bne",  "t1", "t2", "parent_fail"),    # CoW isolation check
    (None,          "addi", "a0", "zero", 1),
    (None,          "addi", "a1", "zero", "MSG_PARENT"),
    (None,          "addi", "a2", "zero", "MSG_PARENT_LEN"),
    (None,          "addi", "a7", "zero", SYS_WRITE),
    (None,          "ecall"),
    (None,          "addi", "a0", "zero", 0),
    (None,          "addi", "a7", "zero", SYS_EXIT),
    (None,          "ecall"),                          # exit(0)
    ("parent_fail", "addi", "a0", "zero", 2),
    (None,          "addi", "a7", "zero", SYS_EXIT),
    (None,          "ecall"),                          # exit(2)
]


def layout():
    labels = {}
    for i, ins in enumerate(PROGRAM):
        if ins[0] is not None:
            labels[ins[0]] = 4 * i
    code_end = 4 * len(PROGRAM)
    shared = (code_end + 7) & ~7
    status = shared + 8
    msg_child = status + 8
    msg_parent = msg_child + len(MSG_CHILD)
    labels.update({
        "SHARED": shared,
        "STATUS": status,
        "MSG_CHILD": msg_child,
        "MSG_CHILD_LEN": len(MSG_CHILD),
        "MSG_PARENT": msg_parent,
        "MSG_PARENT_LEN": len(MSG_PARENT),
    })
    data = bytearray()
    data += struct.pack("<II", ORIG_VALUE, 0)          # SHARED (+pad)
    data += struct.pack("<II", 0xFFFFFFFF, 0)          # STATUS (+pad), sentinel
    data += MSG_CHILD + MSG_PARENT
    return labels, data


# ---------------------------------------------------------------------------
# Encoder
# ---------------------------------------------------------------------------
def imm12(v):
    if not -2048 <= v <= 2047:
        raise ValueError(f"immediate {v} out of 12-bit range")
    return v & 0xFFF


def enc_i(op, f3, rd, rs1, imm):
    return (imm12(imm) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op


def enc_s(op, f3, rs1, rs2, imm):
    i = imm12(imm)
    return ((i >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((i & 0x1F) << 7) | op


def enc_b(f3, rs1, rs2, off):
    if off % 2 or not -4096 <= off <= 4094:
        raise ValueError(f"bad branch offset {off}")
    o = off & 0x1FFF
    return (((o >> 12) & 1) << 31) | (((o >> 5) & 0x3F) << 25) | (rs2 << 20) | (rs1 << 15) | \
           (f3 << 12) | (((o >> 1) & 0xF) << 8) | (((o >> 11) & 1) << 7) | 0x63


BRANCH_F3 = {"beq": 0, "bne": 1, "blt": 4, "bge": 5}


def resolve(v, labels):
    return labels[v] if isinstance(v, str) else v


def assemble(labels):
    words = []
    for i, ins in enumerate(PROGRAM):
        pc = 4 * i
        m = ins[1]
        if m == "ecall":
            words.append(0x00000073)
        elif m == "addi":
            words.append(enc_i(0x13, 0, REG[ins[2]], REG[ins[3]], resolve(ins[4], labels)))
        elif m == "lw":
            words.append(enc_i(0x03, 2, REG[ins[2]], REG[ins[4]], ins[3]))
        elif m == "sw":
            words.append(enc_s(0x23, 2, REG[ins[4]], REG[ins[2]], ins[3]))
        elif m in BRANCH_F3:
            words.append(enc_b(BRANCH_F3[m], REG[ins[2]], REG[ins[3]], labels[ins[4]] - pc))
        else:
            raise ValueError(f"unsupported mnemonic {m}")
    return words


# ---------------------------------------------------------------------------
# Independent decoder (shares no code with the encoder above)
# ---------------------------------------------------------------------------
def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def decode(w):
    op = w & 0x7F
    rd = (w >> 7) & 0x1F
    f3 = (w >> 12) & 0x7
    rs1 = (w >> 15) & 0x1F
    rs2 = (w >> 20) & 0x1F
    if w == 0x00000073:
        return ("ecall",)
    if op == 0x13 and f3 == 0:
        return ("addi", rd, rs1, sext(w >> 20, 12))
    if op == 0x03 and f3 == 2:
        return ("lw", rd, rs1, sext(w >> 20, 12))
    if op == 0x23 and f3 == 2:
        return ("sw", rs2, rs1, sext(((w >> 25) << 5) | ((w >> 7) & 0x1F), 12))
    if op == 0x63:
        imm = (((w >> 31) & 1) << 12) | (((w >> 7) & 1) << 11) | \
              (((w >> 25) & 0x3F) << 5) | (((w >> 8) & 0xF) << 1)
        name = {0: "beq", 1: "bne", 4: "blt", 5: "bge"}.get(f3)
        if name:
            return (name, rs1, rs2, sext(imm, 13))
    raise ValueError(f"cannot decode 0x{w:08x}")


def disasm(d, pc):
    m = d[0]
    if m == "ecall":
        return "ecall"
    if m == "addi":
        return f"addi {REGNAME[d[1]]}, {REGNAME[d[2]]}, {d[3]}"
    if m == "lw":
        return f"lw   {REGNAME[d[1]]}, {d[3]}({REGNAME[d[2]]})"
    if m == "sw":
        return f"sw   {REGNAME[d[1]]}, {d[3]}({REGNAME[d[2]]})"
    return f"{m:<4} {REGNAME[d[1]]}, {REGNAME[d[2]]}, 0x{pc + d[3]:x}"


def cross_check(words, labels):
    for i, (w, ins) in enumerate(zip(words, PROGRAM)):
        pc = 4 * i
        d = decode(w)
        m = ins[1]
        if m == "ecall":
            exp = ("ecall",)
        elif m == "addi":
            exp = ("addi", REG[ins[2]], REG[ins[3]], resolve(ins[4], labels))
        elif m == "lw":
            exp = ("lw", REG[ins[2]], REG[ins[4]], ins[3])
        elif m == "sw":
            exp = ("sw", REG[ins[2]], REG[ins[4]], ins[3])
        else:
            exp = (m, REG[ins[2]], REG[ins[3]], labels[ins[4]] - pc)
        if d != exp:
            raise AssertionError(f"pc=0x{pc:x}: decoded {d} != source {exp}")


# ---------------------------------------------------------------------------
# Minimal RV64I interpreter with fork/wait/exit/write syscall emulation
# ---------------------------------------------------------------------------
class Proc:
    def __init__(self, pid, mem, pc=0, regs=None, parent=None):
        self.pid, self.mem, self.pc = pid, mem, pc
        self.regs = list(regs) if regs else [0] * 32
        self.parent, self.exited, self.status = parent, False, None
        self.waiting_status_ptr = None


def simulate(image):
    out = bytearray()
    procs = [Proc(1, bytearray(image) + bytearray(4096))]
    next_pid = 2
    run_queue = [procs[0]]
    steps = 0
    while run_queue:
        p = run_queue[0]
        steps += 1
        if steps > 10000:
            raise AssertionError("simulation did not terminate")
        w = struct.unpack_from("<I", p.mem, p.pc)[0]
        d = decode(w)
        r = p.regs
        npc = p.pc + 4
        m = d[0]
        if m == "addi":
            r[d[1]] = (r[d[2]] + d[3]) & (2**64 - 1)
        elif m == "lw":
            v = struct.unpack_from("<i", p.mem, (r[d[2]] + d[3]) & (2**64 - 1))[0]
            r[d[1]] = v & (2**64 - 1)
        elif m == "sw":
            struct.pack_into("<I", p.mem, (r[d[2]] + d[3]) & (2**64 - 1), r[d[1]] & 0xFFFFFFFF)
        elif m in ("beq", "bne", "blt", "bge"):
            a, b = sext(r[d[1]], 64), sext(r[d[2]], 64)
            taken = {"beq": a == b, "bne": a != b, "blt": a < b, "bge": a >= b}[m]
            if taken:
                npc = p.pc + d[3]
        elif m == "ecall":
            num = r[17]
            if num == SYS_FORK:
                child = Proc(next_pid, bytearray(p.mem), npc, r, parent=p)  # CoW == private copy
                next_pid += 1
                child.regs[10] = 0
                r[10] = child.pid
                procs.append(child)
                run_queue.append(child)
            elif num == SYS_WRITE:
                ptr, ln = r[11], r[12]
                out += p.mem[ptr:ptr + ln]
                r[10] = ln
            elif num == SYS_EXIT:
                p.exited, p.status = True, sext(r[10], 64)
                run_queue.pop(0)
                par = p.parent
                if par and par.waiting_status_ptr is not None:
                    struct.pack_into("<i", par.mem, par.waiting_status_ptr, p.status)
                    par.regs[10] = p.pid
                    par.waiting_status_ptr = None
                    run_queue.append(par)
                continue
            elif num == SYS_WAIT:
                kids = [c for c in procs if c.parent is p]
                done = [c for c in kids if c.exited]
                if done:
                    c = done[0]
                    if r[10]:
                        struct.pack_into("<i", p.mem, r[10], c.status)
                    r[10] = c.pid
                    c.parent = None
                elif kids:
                    p.waiting_status_ptr = r[10] if r[10] else None
                    p.pc = npc
                    run_queue.pop(0)          # block until a child exits
                    continue
                else:
                    r[10] = 2**64 - 1
            else:
                raise AssertionError(f"unexpected syscall {num}")
        r[0] = 0
        p.pc = npc
    return out, procs[0].status


# ---------------------------------------------------------------------------
# C emitter
# ---------------------------------------------------------------------------
def emit_c(words, labels, data):
    code_end = 4 * len(words)
    lines = []
    lines.append("/*")
    lines.append(" * user/initcode.c")
    lines.append(" *")
    lines.append(" * GENERATED by user/gen_initcode.py -- do not edit by hand.")
    lines.append(" *")
    lines.append(" * RV64I U-mode init program loaded at user VA 0 by proc_create_user():")
    lines.append(" *   1. fork()                         (SYS_fork, Copy-on-Write address space)")
    lines.append(" *   2. child: store to shared word    (EXC_STORE_PAGE_FAULT -> CoW copy)")
    lines.append(" *             write(msg), exit(0)")
    lines.append(" *   3. parent: wait(&status)          (kernel copyout() into a CoW page)")
    lines.append(" *              verify status == 0 and shared word still == original value")
    lines.append(" *              write(msg), exit(0)")
    lines.append(" * Exit codes: 0 = pass, 2 = parent check failed, 3 = child check failed.")
    lines.append(" *")
    lines.append(" * Every instruction word below was encoded, independently decoded, and")
    lines.append(" * executed in an RV64I interpreter by the generator before being emitted.")
    lines.append(" */")
    lines.append("")
    lines.append('#include "types.h"')
    lines.append("")
    lines.append("const uint8_t user_initcode[] __attribute__((aligned(8))) = {")
    names_at = {v: k for k, v in labels.items()
                if k in ("_start", "child", "child_fail", "parent", "parent_fail")}
    for i, w in enumerate(words):
        pc = 4 * i
        if pc in names_at:
            lines.append(f"    /* {names_at[pc]}: */")
        b = struct.pack("<I", w)
        bytes_s = ", ".join(f"0x{x:02x}" for x in b)
        lines.append(f"    {bytes_s},  /* 0x{pc:03x}: {w:08x}  {disasm(decode(w), pc)} */")
    pad = labels["SHARED"] - code_end
    if pad:
        lines.append("    " + ", ".join(["0x00"] * pad) + ",  /* alignment padding */")
    lines.append(f"    /* 0x{labels['SHARED']:03x}: SHARED word (0x{ORIG_VALUE:x}) + pad */")
    lines.append("    " + ", ".join(f"0x{x:02x}" for x in data[0:8]) + ",")
    lines.append(f"    /* 0x{labels['STATUS']:03x}: STATUS word (sentinel 0xffffffff) + pad */")
    lines.append("    " + ", ".join(f"0x{x:02x}" for x in data[8:16]) + ",")
    for name, msg in (("MSG_CHILD", MSG_CHILD), ("MSG_PARENT", MSG_PARENT)):
        off = labels[name]
        rel = off - labels["SHARED"]
        chunk = data[rel:rel + len(msg)]
        text = msg.decode().replace("\n", "\\n")
        lines.append(f'    /* 0x{off:03x}: {name} "{text}" ({len(msg)} bytes) */')
        for j in range(0, len(chunk), 12):
            lines.append("    " + ", ".join(f"0x{x:02x}" for x in chunk[j:j + 12]) + ",")
    lines.append("};")
    lines.append("")
    lines.append("const size_t user_initcode_size = sizeof(user_initcode);")
    lines.append("")
    return "\n".join(lines)


def main():
    labels, data = layout()
    words = assemble(labels)
    cross_check(words, labels)

    image = b"".join(struct.pack("<I", w) for w in words)
    image += b"\x00" * (labels["SHARED"] - len(image)) + bytes(data)

    out, status = simulate(image)
    expected = MSG_CHILD + MSG_PARENT
    if out != expected or status != 0:
        raise AssertionError(f"simulation mismatch: out={bytes(out)!r} status={status}")

    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "initcode.c")
    with open(path, "w", encoding="utf-8") as f:
        f.write(emit_c(words, labels, data))
    print(f"[gen_initcode] {len(words)} instructions encode/decode cross-checked")
    print(f"[gen_initcode] RV64I simulation output: {bytes(out)!r}, init exit status {status}")
    print(f"[gen_initcode] wrote {path} ({len(image)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
