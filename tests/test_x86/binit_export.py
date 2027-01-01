#!/usr/bin/env python3
"""Stream BiNit (binit.wazab.in) single-instruction test cases for the AArchX harness.

Usage: binit_export.py <data_dir> <out> [--state N | --all] [--shard K/N] [--limit M]

The dataset has 1,718,948 test_result rows; loading them all with a join in
DuckDB needs >12 GB and OOMs a 16 GB CI runner, so this streams:
test_cases (11,557 rows) is loaded once into a dict, then test_results is read
with fetchmany() in 50k-row batches and written out as it goes.

Output lines (space separated):
  tcid ophex undef <8 initial gprs> <flags> <mem-present> <mem0> <8 expected gprs> <flags> <mem-present> <mem0> <exc>

`exc` is '-' for a normal outcome, else the dataset's exception_kind with spaces
turned into underscores (Division_Error, Invalid_Opcode, General_Protection_Fault,
Breakpoint, Debug, Segment_Not_Present).  Expected fields are '-' for an exception.

Sharding: --shard K/N keeps test cases whose test_case_id % N == K, so the 4 CI
matrix jobs partition the dataset without overlap.

Skips only what is not a property of x86 semantics:
  * cmpxchg16b (the dataset stores only 8 bytes of the 16-byte memory operand)
  * shld/shrd on a 16-bit operand with count >= 16 (SDM: undefined)
"""
import json, sys, duckdb

def parse_args(argv):
    if len(argv) < 3:
        sys.exit('usage: export.py <data_dir> <out> [--state N | --all] [--shard K/N] [--limit M]')
    data_dir, out = argv[1], argv[2]
    mode, state_idx, shard, limit = 'state', 0, (0, 1), 0
    i = 3
    while i < len(argv):
        a = argv[i]
        if a == '--all': mode = 'all'
        elif a == '--state': i += 1; mode, state_idx = 'state', int(argv[i])
        elif a == '--shard': i += 1; k, n = argv[i].split('/'); shard = (int(k), int(n))
        elif a == '--limit': i += 1; limit = int(argv[i])
        else: sys.exit('unknown option ' + a)
        i += 1
    return data_dir, out, mode, state_idx, shard, limit

data_dir, out, mode, state_idx, shard, limit = parse_args(sys.argv)

con = duckdb.connect()
con.execute("SET threads TO 2")
con.execute("SET memory_limit='2GB'")
con.execute("SET preserve_insertion_order=false")
for t in ('instructions', 'test_cases', 'test_results'):
    con.execute(f"create view {t} as select * from '{data_dir}/{t}.parquet'")

FL = {'CF': 0, 'PF': 1, 'AF': 2, 'ZF': 3, 'SF': 4, 'OF': 5}
regs = ['rax', 'rbx', 'rcx', 'rdx', 'r8', 'r9', 'rbp', 'rsp']

_WORD_REGS = {'ax', 'bx', 'cx', 'dx', 'si', 'di', 'bp', 'sp'}

def _is_word_dest(part0: str) -> bool:
    """part0 is '<mnemonic> <dest>'; True when the destination is 16-bit."""
    bits = part0.strip().lower().split(None, 1)
    if len(bits) != 2:
        return False
    d = bits[1].strip()
    if 'word ptr' in d:
        return True
    if d in _WORD_REGS:
        return True
    return d.startswith('r') and d.endswith('w') and d[1:-1].isdigit()

def skip(instruction: str) -> bool:
    """Rows whose oracle value is not a property of the x86 semantics."""
    s = instruction.strip().lower()
    if 'cmpxchg16b' in s:
        return True
    if s.startswith(('shld ', 'shrd ')):
        parts = s.split(',')
        if len(parts) == 3 and parts[2].strip() != 'cl' and _is_word_dest(parts[0]):
            # 16-bit shld/shrd with a count >= the operand width is undefined
            # (SDM).  CL counts are filtered per state below, where CL is known.
            rest = parts[0].split(None, 1)
            if len(rest) == 2:
                try:
                    c = int(parts[2].strip(), 0) & 31
                except ValueError:
                    return False
                if c >= 16:
                    return True
    return False


def bt_mem_offset_reg(instruction: str):
    """For bts/btr/btc/bt with a memory operand and a register bit offset,
    return the offset register name, else None."""
    s = instruction.strip().lower()
    if not s.startswith(('bt ', 'bts ', 'btr ', 'btc ')):
        return None
    if 'ptr [' not in s and '[' not in s:
        return None
    parts = s.split(',')
    if len(parts) != 2:
        return None
    reg = parts[1].strip()
    if reg.startswith(('e', 'r')) or reg in ('ax', 'bx', 'cx', 'dx', 'si', 'di', 'bp', 'sp'):
        return reg
    return None


def _reg_key(reg: str) -> str:
    names = {'eax': 'rax', 'ebx': 'rbx', 'ecx': 'rcx', 'edx': 'rdx',
             'ax': 'rax', 'bx': 'rbx', 'cx': 'rcx', 'dx': 'rdx',
             'al': 'rax', 'bl': 'rbx', 'cl': 'rcx', 'dl': 'rdx'}
    return names.get(reg, reg)


def bt_offset_out_of_window(instruction: str, st: dict) -> bool:
    """bts/bt/btr/btc memory form with a register bit offset: the dataset only
    records 8 bytes (64 bits) of the memory operand; an offset outside [0,64)
    reads or writes beyond the recorded window, so its oracle value is not
    comparable."""
    reg = bt_mem_offset_reg(instruction)
    if reg is None:
        return False
    key = _reg_key(reg)
    v = int(st.get(key, 0)) & 0xffffffffffffffff
    if v >= (1 << 63):
        v -= (1 << 64)          # register bit offset is signed
    return v < 0 or v >= 64

# test_cases + instructions is small enough to hold in a dict (11.5k rows)
cases = {}
for tcid, opcode, instr, undef, states in con.execute("""
    select tc.test_case_id, tc.opcode, tc.instruction, i.undefined_flags, tc.initial_states
    from test_cases tc join instructions i using(instruction_id)
""").fetchall():
    if skip(instr):
        continue
    if shard[1] > 1 and tcid % shard[1] != shard[0]:
        continue
    um = 0
    for u in (undef or []):
        um |= 1 << FL.get(u, 31)
    cases[tcid] = (opcode, um, json.loads(states), instr)

where = f"where tr.state_index = {state_idx}" if mode == 'state' else ''
if shard[1] > 1:
    where = (where + ' and ' if where else 'where ') + f'tr.test_case_id % {shard[1]} = {shard[0]}'

res = con.execute(f"""
    select tr.test_case_id, tr.state_index, tr.final_state, tr.exception_kind
    from test_results tr {where}
    order by tr.test_case_id, tr.state_index
""")

def is_word_shift_cl(instruction: str) -> bool:
    """16-bit shld/shrd whose count comes from CL (SDM: undefined when CL >= 16).

    Seen through the mnemonic text, not the opcode bytes: the opcode can carry a
    REX prefix (0x43 before 0f) that a prefix-based match misses.
    """
    s = instruction.strip().lower()
    if not (s.startswith(('shld ', 'shrd ')) and s.endswith(', cl')):
        return False
    if 'word ptr' in s:
        return True
    # register form: 16-bit destination (ax/bx/cx/dx/si/di/bp/sp or rNw)
    first = s.split(None, 1)[1].split(',')[0].strip()
    return first in ('ax', 'bx', 'cx', 'dx', 'si', 'di', 'bp', 'sp') or \
           (first.startswith('r') and first.endswith('w'))

def v(d, k):
    return str(d[k]) if d is not None and k in d else '-'

n = 0
with open(out, 'w') as f:
    while True:
        batch = res.fetchmany(50000)
        if not batch:
            break
        buf = []
        for tcid, sidx, fin_json, exc in batch:
            case = cases.get(tcid)
            if case is None:
                continue
            opcode, um, states, instr = case
            if sidx >= len(states):
                continue
            st = states[sidx]
            if is_word_shift_cl(instr):
                # 16-bit shld/shrd with CL >= 16: undefined per the SDM
                if (st.get('rcx', 0) & 31) >= 16:
                    continue
            if bt_offset_out_of_window(instr, st):
                continue
            init = [str(st.get(r, 0)) for r in regs] + [str(st.get('flag', 0)),
                    ('1' if 'mem0_value' in st else '0'), str(st.get('mem0_value', 0))]
            if exc:
                fin = ['-'] * 8 + ['-', '0', '-']
                ex = str(exc).replace(' ', '_')
            else:
                d = json.loads(fin_json) if fin_json else {}
                fin = [v(d, r) for r in regs] + [v(d, 'flag'),
                       ('1' if 'mem0_value' in d else '0'), v(d, 'mem0_value')]
                ex = '-'
            buf.append('%d %s %d %s %s %s' % (tcid, opcode, um, ' '.join(init), ' '.join(fin), ex))
            n += 1
            if limit and n >= limit:
                break
        f.write('\n'.join(buf) + ('\n' if buf else ''))
        if limit and n >= limit:
            break
print('wrote', n, 'to', out)
