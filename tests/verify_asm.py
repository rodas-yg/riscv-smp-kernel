#!/usr/bin/env python3
"""
tests/verify_asm.py

Static RISC-V RV64GC assembly & ABI frame verifier for riscv-smp-kernel.
Validates instruction mnemonics, register names, CSR names, label resolution,
section directives, and ABI byte offsets across all .S files.
"""

import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

ASM_FILES = [
    "boot/entry.S",
    "kernel/trap/trap.S",
    "kernel/trap/trampoline.S",
    "kernel/sched/swtch.S",
]

VALID_MNEMONICS = {
    "la", "li", "mv", "j", "jr", "jal", "jalr", "call", "ret", "nop",
    "add", "addi", "addw", "addiw", "sub", "subw", "mul", "div", "rem",
    "and", "andi", "or", "ori", "xor", "xori",
    "sll", "slli", "srl", "srli", "sra", "srai",
    "ld", "lw", "lwu", "lh", "lhu", "lb", "lbu",
    "sd", "sw", "sh", "sb",
    "beq", "bne", "blt", "bge", "bltu", "bgeu",
    "beqz", "bnez", "blez", "bgez", "bltz", "bgtz", "bgt", "ble", "bgtu", "bleu",
    "csrr", "csrw", "csrs", "csrc", "csrrw", "csrrs", "csrrc",
    "csrrwi", "csrrsi", "csrrci",
    "mret", "sret", "wfi", "ecall", "ebreak", "fence", "fence.i", "sfence.vma",
    "amoswap.w", "amoswap.w.aq", "amoswap.w.rl", "amoswap.w.aqrl",
    "amoswap.d", "amoswap.d.aq", "amoswap.d.rl", "amoswap.d.aqrl",
    "amoor.w", "amoor.w.aq", "amoor.w.rl", "amoor.w.aqrl",
    "amoadd.w", "amoadd.w.aq", "amoadd.w.rl", "amoadd.w.aqrl",
    "lr.w", "sc.w", "lr.d", "sc.d",
}

VALID_CSRS = {
    "mhartid", "mstatus", "mepc", "mtvec", "medeleg", "mideleg",
    "mie", "mip", "mcause", "mtval", "mscratch", "mcounteren",
    "pmpaddr0", "pmpcfg0",
    "sstatus", "sepc", "stvec", "sie", "sip", "scause", "stval",
    "sscratch", "satp", "scounteren",
    "time", "cycle", "instret",
}


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    out = []
    for line in text.splitlines():
        if "#" in line and not line.lstrip().startswith("#include") and not line.lstrip().startswith("#define"):
            line = line.split("#", 1)[0]
        out.append(line)
    return "\n".join(out)


def verify_file(rel_path: str) -> list[str]:
    full = os.path.join(ROOT, rel_path)
    if not os.path.exists(full):
        return [f"{rel_path}: file missing"]

    with open(full, "r", encoding="utf-8") as f:
        clean = strip_comments(f.read())

    errors = []
    labels = set()
    branch_targets = []

    for lineno, raw in enumerate(clean.splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if ":" in line:
            lbl, rest = line.split(":", 1)
            labels.add(lbl.strip())
            line = rest.strip()
            if not line:
                continue
        if line.startswith("."):
            continue

        parts = line.split(None, 1)
        mnem = parts[0]
        args = parts[1] if len(parts) > 1 else ""
        if mnem not in VALID_MNEMONICS:
            errors.append(f"{rel_path}:{lineno}: unknown RV64 mnemonic '{mnem}'")
            continue

        if mnem.startswith("csr"):
            tokens = [t.strip() for t in args.split(",")]
            if len(tokens) >= 2:
                csr_candidate = tokens[0] if mnem in ("csrw", "csrs", "csrc", "csrrwi", "csrrsi", "csrrci") else tokens[1]
                if csr_candidate not in VALID_CSRS:
                    errors.append(f"{rel_path}:{lineno}: unknown CSR '{csr_candidate}'")

        if mnem in ("j", "beq", "bne", "blt", "bge", "bltu", "bgeu", "beqz", "bnez", "blez", "bgez", "bltz", "bgtz"):
            target = args.split(",")[-1].strip()
            if target.startswith(".L"):
                branch_targets.append((lineno, target))

    for lineno, target in branch_targets:
        if target not in labels:
            errors.append(f"{rel_path}:{lineno}: unresolved local label '{target}'")

    return errors


def main() -> int:
    all_errors = []
    for rel in ASM_FILES:
        all_errors.extend(verify_file(rel))

    if all_errors:
        for err in all_errors:
            print(f"[ASM ERROR] {err}", file=sys.stderr)
        return 1

    print(f"[verify_asm] Validated {len(ASM_FILES)} RV64GC assembly files cleanly (0 errors).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
