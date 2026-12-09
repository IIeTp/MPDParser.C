#!/usr/bin/env python3
"""Check the x64 DASH delimiter scan in the native Release object."""

import argparse
from collections import defaultdict
from pathlib import Path
import re
import subprocess
import sys


def disassemble(objdump, object_path):
    result = subprocess.run(
        [objdump, '-d', '--no-show-raw-insn', '--x86-asm-syntax=att', '--print-imm-hex',
         '--disassemble-symbols=find_pair', str(object_path)],
        check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding='utf-8',
    )
    if not re.search(r'\bfile format (?:coff|elf64)-x86-64\s*$', result.stdout, re.MULTILINE):
        raise ValueError('expected an x64 COFF or ELF Release object')
    _, label, body = result.stdout.partition('<find_pair>:')
    if not label:
        raise ValueError('find_pair symbol missing from the Release object')

    instructions = {}
    for line in body.splitlines():
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        match = re.fullmatch(r'([\da-f]+):\s+(?:repz?\s+)?([\w.]+)(?:\s+(.*))?', line)
        if not match:
            raise ValueError(f'cannot read find_pair instruction {line!r}')
        address, opcode, operands = match.groups()
        instructions[int(address, 16)] = opcode, operands or ''
    if not instructions:
        raise ValueError('find_pair has no instructions in the Release object')
    return instructions


def control_flow(instructions):
    addresses = list(instructions)
    forward = defaultdict(set)
    reverse = defaultdict(set)
    for index, address in enumerate(addresses):
        opcode, operands = instructions[address]
        if opcode.startswith('j'):
            target = re.match(r'0x([\da-f]+)\b', operands)
            if not target or int(target[1], 16) not in instructions:
                raise ValueError(f'unresolved find_pair branch at {address:#x}')
            forward[address].add(int(target[1], 16))
        if not opcode.startswith(('jmp', 'ret')) and index + 1 < len(addresses):
            forward[address].add(addresses[index + 1])
        for successor in forward[address]:
            reverse[successor].add(address)
    return forward, reverse


def reachable(edges, start):
    seen = set()
    pending = list(edges[start])
    while pending:
        address = pending.pop()
        if address not in seen:
            seen.add(address)
            pending.extend(edges[address] - seen)
    return seen


def stride_updates(instructions, loop):
    """Find explicit 16-byte induction updates, including LEA encodings."""
    for address in loop:
        opcode, operands = instructions[address]
        if opcode in ('addq', 'addl', 'subq', 'subl'):
            match = re.fullmatch(r'\$(-?0x10),\s*(%\w+)', operands)
            if match:
                stride = int(match[1], 16)
                yield match[2], -stride if opcode.startswith('sub') else stride
        if opcode in ('leaq', 'leal'):
            match = re.fullmatch(r'(-?0x10)\((%\w+)\),\s*\2', operands)
            if match:
                yield match[2], int(match[1], 16)


def check_find_pair(instructions):
    forward, reverse = control_flow(instructions)
    entry = next(iter(instructions))
    entered = reachable(forward, entry) | {entry}
    comparisons = {'pcmpeqb', 'vpcmpeqb'}
    masks = {'pmovmskb', 'vpmovmskb'}
    bit_scan = {'bsf', 'bsfl', 'bsfq', 'tzcnt', 'tzcntl', 'tzcntq'}
    # Forward and reverse reachability identify cycles without relying on the
    # order of hot and cold blocks chosen by the compiler.
    loops = set()
    for address, (opcode, _) in instructions.items():
        if address in entered and opcode in comparisons:
            cycle = reachable(forward, address) & reachable(reverse, address)
            if cycle:
                loops.add(frozenset(cycle))
    if not loops:
        raise ValueError('find_pair has no reachable SIMD byte comparison loop')

    addresses = list(instructions)
    previous = dict(zip(addresses[1:], addresses))
    failures = []
    for loop in loops:
        opcodes = [instructions[address][0] for address in loop]
        if any(opcode in bit_scan for opcode in opcodes):
            failures.append('find_pair scans set bits inside the SIMD loop instead of extracting a matched pair on exit')
        if sum(opcode in comparisons for opcode in opcodes) < 2 or masks.isdisjoint(opcodes):
            failures.append('find_pair no longer compares both delimiter bytes in a SIMD mask')

        # A separate remaining-byte counter is redundant when the cursor can be
        # compared directly with a fixed end. Check only a block-bound loop exit.
        strides = set(stride_updates(instructions, loop))
        for address in loop:
            if address not in previous or len(forward[address]) != 2 or forward[address] <= loop:
                continue
            opcode, operands = instructions[previous[address]]
            if opcode in ('cmpq', 'cmpl'):
                bound = re.fullmatch(r'\$0x(?:f|10|11),\s*(%\w+)', operands)
                if bound and (bound[1], -16) in strides and any(stride == 16 for _, stride in strides):
                    failures.append('find_pair updates a separate remaining-byte count on every SIMD block')
                    break
    if failures:
        raise ValueError('\n'.join(dict.fromkeys(failures)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--objdump', default='llvm-objdump', help='LLVM objdump executable')
    parser.add_argument('object', type=Path, help='Release dash-xml object (.obj or .o)')
    args = parser.parse_args()
    try:
        check_find_pair(disassemble(args.objdump, args.object))
    except subprocess.CalledProcessError as error:
        print(f'{args.object}: llvm-objdump failed with exit {error.returncode}\n{error.stderr}', file=sys.stderr)
        return 1
    except (OSError, ValueError) as error:
        print(f'{args.object}: {error}', file=sys.stderr)
        return 1
    print(f'{args.object}: x64 find_pair SIMD mask and loop bound verified')
    return 0


if __name__ == '__main__':
    sys.exit(main())
