"""Minimal R3000A disassembler for debugging.

Usage: python disasm.py <psx.exe> <start_hex> [count]
"""
import struct
import sys

REG = ['zero', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3', 't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
       's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7', 't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra']


def sx(v):
    return v - 0x10000 if v & 0x8000 else v


def dis(w, a):
    op, rs, rt, rd, sa, fn, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63, w & 0xFFFF
    R = REG
    if w == 0:
        return 'nop'
    if op == 0:
        names = {0: 'sll', 2: 'srl', 3: 'sra', 4: 'sllv', 6: 'srlv', 7: 'srav', 8: 'jr', 9: 'jalr', 12: 'syscall', 13: 'break',
                 16: 'mfhi', 17: 'mthi', 18: 'mflo', 19: 'mtlo', 24: 'mult', 25: 'multu', 26: 'div', 27: 'divu',
                 32: 'add', 33: 'addu', 34: 'sub', 35: 'subu', 36: 'and', 37: 'or', 38: 'xor', 39: 'nor', 42: 'slt', 43: 'sltu'}
        n = names.get(fn, f'special{fn}')
        if fn in (0, 2, 3): return f'{n} {R[rd]}, {R[rt]}, {sa}'
        if fn in (4, 6, 7): return f'{n} {R[rd]}, {R[rt]}, {R[rs]}'
        if fn == 8: return f'jr {R[rs]}'
        if fn == 9: return f'jalr {R[rd]}, {R[rs]}'
        if fn in (12, 13): return n
        if fn in (16, 18): return f'{n} {R[rd]}'
        if fn in (17, 19): return f'{n} {R[rs]}'
        if fn in (24, 25, 26, 27): return f'{n} {R[rs]}, {R[rt]}'
        return f'{n} {R[rd]}, {R[rs]}, {R[rt]}'
    if op == 1:
        n = {0: 'bltz', 1: 'bgez', 16: 'bltzal', 17: 'bgezal'}.get(rt, 'regimm')
        return f'{n} {R[rs]}, {a + 4 + sx(imm) * 4:08x}'
    if op in (2, 3):
        return f'{"j" if op == 2 else "jal"} {((a + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2):08x}'
    if op in (4, 5):
        return f'{"beq" if op == 4 else "bne"} {R[rs]}, {R[rt]}, {a + 4 + sx(imm) * 4:08x}'
    if op in (6, 7):
        return f'{"blez" if op == 6 else "bgtz"} {R[rs]}, {a + 4 + sx(imm) * 4:08x}'
    alu = {8: 'addi', 9: 'addiu', 10: 'slti', 11: 'sltiu', 12: 'andi', 13: 'ori', 14: 'xori'}
    if op in alu:
        v = imm if op >= 12 else sx(imm)
        return f'{alu[op]} {R[rt]}, {R[rs]}, {v:#x}'
    if op == 15: return f'lui {R[rt]}, {imm:#x}'
    if op == 16:
        if rs == 0: return f'mfc0 {R[rt]}, cop0r{rd}'
        if rs == 4: return f'mtc0 {R[rt]}, cop0r{rd}'
        return 'rfe' if fn == 16 else f'cop0 {w:08x}'
    if op == 18:
        if rs == 0: return f'mfc2 {R[rt]}, gd{rd}'
        if rs == 2: return f'cfc2 {R[rt]}, gc{rd}'
        if rs == 4: return f'mtc2 {R[rt]}, gd{rd}'
        if rs == 6: return f'ctc2 {R[rt]}, gc{rd}'
        return f'gte {w & 0x1FFFFFF:07x}'
    mem = {32: 'lb', 33: 'lh', 34: 'lwl', 35: 'lw', 36: 'lbu', 37: 'lhu', 38: 'lwr', 40: 'sb', 41: 'sh', 42: 'swl', 43: 'sw',
           46: 'swr', 50: 'lwc2', 58: 'swc2'}
    if op in mem:
        return f'{mem[op]} {R[rt] if op not in (50, 58) else "gd%d" % rt}, {sx(imm)}({R[rs]})'
    return f'.word {w:08x}'


def main():
    d = open(sys.argv[1], 'rb').read()
    if d[:8] == b'PS-X EXE':
        base = struct.unpack_from('<I', d, 0x18)[0]
    else:                      # raw RAM dump: map so that o = a - base + 0x800
        base = 0x80000000 + 0x800
    a = int(sys.argv[2], 16)
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 32
    for i in range(n):
        o = a - base + 0x800
        w = struct.unpack_from('<I', d, o)[0]
        print(f'{a:08x}: {w:08x}  {dis(w, a)}')
        a += 4


if __name__ == '__main__':
    main()
