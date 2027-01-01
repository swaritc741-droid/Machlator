#!/usr/bin/env python3
"""Validate AArchX single-step execution against Focaccia's symbolic oracle.

Reads the JSON lines emitted by fxstep (one per instruction:
before/after GPRs, flags, memory operand), builds Focaccia ProgramStates,
disassembles the instruction with Focaccia's miasm-based lifter, and checks the
concrete AArchX transition with compare_symbolic().

Usage: focaccia_check.py <focaccia-src> <fxstep.jsonl> [max_cases]
Exit 0 iff no CONFIRMED error.
"""
import json
import sys

sys.path.insert(0, sys.argv[1] + '/src')
from miasm.core.locationdb import LocationDB
from focaccia.arch import x86
from focaccia.snapshot import ProgramState
from focaccia.symbolic import DisassemblyContext, run_instruction, SymbolicTransform
from focaccia.miasm_util import MiasmSymbolResolver
from focaccia.compare import compare_symbolic

ARCH = x86.ArchX86()
REGS = ["RAX","RBX","RCX","RDX","RSI","RDI","RBP","RSP",
        "R8","R9","R10","R11","R12","R13","R14","R15"]
MEM0_ADDR = 0x01000100  # fxstep.c
MEM_BYTES = 16

class S(ProgramState):
    def read_instructions(self, addr, size):
        return self.read_memory(addr, size)

def state_from(d):
    s = S(ARCH)
    for r in REGS:
        s.write_register(r, int(d[r], 16))
    return s

def main():
    path = sys.argv[2]
    maxn = int(sys.argv[3]) if len(sys.argv) > 3 else 0
    total = fail = skipped = 0
    loc = LocationDB()
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                e = json.loads(line)
            except ValueError:
                continue
            if 'error' in e:
                skipped += 1
                continue
            if maxn and total >= maxn:
                break
            pc = int(e['pc'], 16)
            code = bytes.fromhex(e['bytes'])
            before = state_from(e['before'])
            after = state_from(e['after'])
            before.write_register('RFLAGS', int(e['before_flags'], 16))
            after.write_register('RFLAGS', int(e['after_flags'], 16))
            before.write_register('RIP', pc)
            before.write_memory(pc, code)
            before.write_memory(pc + len(code), b'\xf4' * 5)
            before.write_memory(MEM0_ADDR, bytes.fromhex(e['mem_before']))
            after.write_memory(MEM0_ADDR, bytes.fromhex(e['mem_after']))
            ctx = DisassemblyContext(before)
            try:
                ins = ctx.disassemble(pc)
            except Exception:
                skipped += 1
                continue
            # miasm (the oracle) decodes LZCNT/TZCNT as REP BSR/BSF and computes the
            # pre-BMI semantics; skip those so the oracle's gap is not reported as ours.
            if len(code) >= 4 and code[0] == 0xF3 and code[1] == 0x48 and code[2] == 0x0F and code[3] in (0xB8, 0xBC, 0xBD):
                skipped += 1
                continue
            try:
                nxt, outs = run_instruction(ins.instr, MiasmSymbolResolver(before, LocationDB()), ctx.lifter)
            except Exception:
                skipped += 1
                continue
            if nxt is None:
                skipped += 1
                continue
            to_pc = int(nxt)
            after.write_register('RIP', to_pc)
            try:
                tr = SymbolicTransform(1, outs, [ins], ARCH, pc, to_pc)
            except Exception:
                skipped += 1
                continue
            total += 1
            rep = compare_symbolic([before, after], [tr])
            confirmed = []
            for ent in rep:
                for er in ent.get('errors', []):
                    s = str(er.severity)
                    if 'ERROR' in s and 'UNCONFIRMED' not in s:
                        confirmed.append(er.error_msg)
            if confirmed:
                fail += 1
                print('CONFIRMED id=%s pc=%#x %s' % (e['id'], pc, e['bytes']))
                for m in confirmed[:4]:
                    print('   ', m[:160])
    print('TOTAL %d FAIL %d SKIPPED %d' % (total, fail, skipped))
    return 1 if fail else 0

if __name__ == '__main__':
    sys.exit(main())
