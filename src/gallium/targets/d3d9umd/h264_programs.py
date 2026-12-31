# SPDX-License-Identifier: MIT
"""Writes h264_programs.h, which has the programs that draw H.264 on the 4 series.

usage: python3 h264_programs.py <intel-vaapi-driver> <h264_programs.h>

The first argument is a checkout of Intel's VA-API driver (https://github.com/intel/intel-vaapi-driver) at commit
fd727a4e, and the second one is the file to write. Only the sources in src/shaders/h264 of the driver are read. The
build does not run this script, so the header has to be written again after each change here.

Intel's driver has these programs as source code for all chips, but as machine code only for Ironlake. The machine
code for the 4 series, which the sources call CTG, therefore has to be made here. This takes three steps:

 1. The preprocessor joins the sources, beginning with AllAVC.asm. It knows as much of the C preprocessor as they need.
 2. The assembler translates the result. It knows the part of the language of intel-gen4asm that the sources use, and
    it makes the same choices as intel-gen4asm where the sources leave something open. The encoding of the instructions
    is in volume 4 of the G45 manual.
 3. The header gets the machine code, the places of the programs in it, and the constants that depend on such places.
"""
import argparse
import pathlib
import re

# ---- Preprocessor ----

# The code for the scoreboard in software, which only the 4 series needs, includes two files by a wrong name. The second
# one only matters where file names are case-sensitive.
CORRECT_NAMES = {
    'Soreboard_update.asm': 'scoreboard_update.asm',
    'scoreboard_header.inc': 'Scoreboard_header.inc',
}

# The places of all labels, as a previous run of intel-gen4asm found them. The ones in the driver are for Ironlake. The
# assembler below finds out the right ones on its own.
LABEL_FILE = 'export.inc'

# A thread that smooths a pair of macroblocks reads the last rows of the upper one again for the edge to the lower one. In
# the original it only waits for its writes after both of them, so now and then it still got the old samples. Here it
# waits after each macroblock.
WAIT = 'mov (8) WritebackResponse(0)<1> WritebackResponse(0)'
PAIR_PROGRAMS = {'AVC_ILDB_Child_Mbaff_Y.asm', 'AVC_ILDB_Child_Mbaff_UV.asm'}

COMMENT = re.compile(r'//[^\n]*|/\*.*?\*/', re.DOTALL)
TOKEN = re.compile(r'[A-Za-z_]\w*|\.?\d[\w.]*|.', re.DOTALL)


class Preprocessor:
    def __init__(self, folders, names):
        self.folders = folders
        self.macros = {name: (None, '') for name in names}  # The parameters, or None, and the replacement

    def read(self, name):
        """Returns the lines of a file and of those that it includes."""
        path = next((f / name for f in self.folders if (f / name).is_file()), None)
        if path is None:
            raise SystemExit(f'{name} is missing in the sources')
        # Joining the lines comes before removing the comments, as in C.
        text = COMMENT.sub(' ', path.read_text(encoding='utf-8').replace('\\\n', ''))
        if name in PAIR_PROGRAMS:
            text, waits = re.subn(re.escape(WAIT).replace(r'\ ', r'\s+'), '', text)
            text, places = re.subn(r'\bSKIP_ILDB:|\bILDB_LABEL\(SKIP_ILDB_UV\):', rf'\g<0>\n{WAIT}', text)
            if (waits, places) != (1, 1):
                raise SystemExit(f'{name} is not the expected version')
        lines = []
        groups = []  # For each open #if whether its lines count now, and whether no other branch may count anymore
        for line in text.split('\n'):
            counts = all(group[0] for group in groups)
            directive = re.match(r'\s*#\s*(\w+)\s*(.*?)\s*$', line)
            if not directive:
                if counts and line.strip():
                    lines.append(self.expand(line))
                continue
            command, rest = directive.groups()
            if command in ('if', 'ifdef', 'ifndef'):
                value = counts and self.condition(command, rest)
                groups.append([value, value or not counts])
            elif command in ('elif', 'else'):
                value = not groups[-1][1] and (command == 'else' or self.condition(command, rest))
                groups[-1] = [value, value or groups[-1][1]]
            elif command == 'endif':
                groups.pop()
            elif not counts:
                pass
            elif command == 'include':
                name = rest.strip('"')
                if name != LABEL_FILE:
                    lines += self.read(CORRECT_NAMES.get(name, name))
            elif command == 'define':
                # Only a parenthesis right behind the name begins parameters.
                name, parameters, body = re.fullmatch(r'(\w+)(?:\(([^)]*)\))?\s*(.*)', rest).groups()
                self.macros[name] = (parameters and [p.strip() for p in parameters.split(',')], body)
            elif command == 'undef':
                self.macros.pop(rest, None)
            else:
                raise SystemExit(f'{path.name}: unknown directive {line.strip()}')
        return lines

    def condition(self, command, text):
        if command != 'if' and command != 'elif':
            return (text in self.macros) == (command == 'ifdef')
        text = re.sub(r'defined\s*\(\s*(\w+)\s*\)', lambda m: str(int(m[1] in self.macros)), text)
        if not re.fullmatch(r'[01()!&|\s]+', text):
            raise SystemExit(f'cannot decide #{command} {text}')
        return bool(eval(text.replace('!', ' not ').replace('&&', ' and ').replace('||', ' or ').strip()))

    def expand(self, text, hidden=frozenset()):
        """Replaces the macros. The hidden ones are being replaced already, and C does not do that twice."""
        out = []
        at = 0
        while at < len(text):
            token = TOKEN.match(text, at)[0]
            at += len(token)
            if token not in self.macros or token in hidden:
                out.append(token)
                continue
            parameters, body = self.macros[token]
            if parameters is not None:
                call = re.compile(r'\s*\(').match(text, at)
                if not call:
                    out.append(token)
                    continue
                arguments, at = self.arguments(text, call.end())
                body = self.fill(body, dict(zip(parameters, arguments)), hidden)
            out.append(self.expand(body, hidden | {token}))
        return ''.join(out)

    @staticmethod
    def arguments(text, at):
        """Returns the arguments that begin there, and the place behind their closing parenthesis."""
        found = ['']
        depth = 1
        while True:
            c = text[at]
            at += 1
            depth += (c == '(') - (c == ')')
            if not depth:
                return [a.strip() for a in found], at
            if c == ',' and depth == 1:
                found.append('')
            else:
                found[-1] += c

    def fill(self, body, arguments, hidden):
        """Puts the arguments into the body of a macro. The ones next to ## are not expanded before."""
        def value(m):
            if m[2] not in arguments:
                return (m[1] or '') + m[2]
            return arguments[m[2]] if m[1] or m[3] else self.expand(arguments[m[2]], hidden)
        body = re.sub(r'(##\s*)?\b([A-Za-z_]\w*)\b(?=\s*(##)?)', value, body)
        return re.sub(r'\s*##\s*', '', body)


# ---- Assembler ----

OPCODES = {
    'mov': 1, 'sel': 2, 'and': 5, 'or': 6, 'xor': 7, 'shr': 8, 'shl': 9, 'asr': 12, 'cmp': 16, 'jmpi': 32, 'if': 34,
    'else': 36, 'endif': 37, 'wait': 48, 'send': 49, 'add': 64, 'mul': 65, 'avg': 66, 'mac': 72, 'nop': 126,
}
CONDITIONS = {'z': 1, 'e': 1, 'nz': 2, 'ne': 2, 'g': 3, 'ge': 4, 'l': 5, 'le': 6}
PREDICATES = {None: 1, 'allv': 3, 'any2h': 4, 'all2h': 5, 'any4h': 6, 'any8h': 8, 'any16h': 10, 'all16h': 11}

NO_MASK = 1 << 9
SECOND_HALF = 1 << 12
COMPRESSED = 2 << 12
THREAD_SWITCH = 1 << 15
SATURATE = 1 << 31
OPTIONS = {'NoMask': NO_MASK, 'NoDDClr': 1 << 10, 'NoDDChk': 1 << 11, 'SecHalf': SECOND_HALF, 'Compr': COMPRESSED}

TYPES = {'ud': 0, 'd': 1, 'uw': 2, 'w': 3, 'ub': 4, 'b': 5, 'v': 6}  # The last one is a vector of eight 4-bit numbers.
SIZES = {'ud': 4, 'd': 4, 'uw': 2, 'w': 2, 'ub': 1, 'b': 1}

# The register file, and the number of the first register. All but r and m are in the architecture register file.
ARCHITECTURE, GENERAL, MESSAGE, IMMEDIATE = range(4)
REGISTERS = {
    'r': (GENERAL, 0), 'm': (MESSAGE, 0), 'null': (ARCHITECTURE, 0), 'a': (ARCHITECTURE, 0x10),
    'acc': (ARCHITECTURE, 0x20), 'f': (ARCHITECTURE, 0x30), 'sr': (ARCHITECTURE, 0x70),
    'n': (ARCHITECTURE, 0x90), 'ip': (ARCHITECTURE, 0xa0),
}
REGISTER_BYTES = 32

INSTRUCTION = re.compile(r'''
    (?: \( (?P<inverse>-?) f0\.(?P<tested>[01]) (?: \.(?P<channels>\w+) )? \) \s* )?
    (?P<name>[a-z]+) (?P<saturate>\.sat)? (?: \.(?P<condition>\w+) \.f0\.(?P<written>[01]) )? \s*
    (?: \( \s* (?P<size>\d+) \s* \) \s* )?
    (?P<operands>.*?) \s*
    (?: \{ (?P<options>.*) \} )?''', re.VERBOSE)

# An expression ends at its type or before the next operand. It may have blanks around its operators.
NUMBER = re.compile(r'(?=[-+(~\d])((?:[-+*/()~\da-fA-FxX]|\s+(?=[-+*/)])|(?<=[-+*/(])\s+)+)(?::(\w+))?')
INDIRECT = re.compile(r'r\[a0\.(\d)(?:,([^\]]*))?\]')
REGISTER = re.compile(r'(%s)(\d*)(?:\.(\d+))?(?!\w)' % '|'.join(REGISTERS))
DECLARED = re.compile(r'(\w+)(?:\(((?:[^()]|\([^()]*\))*)\))?')
REGION = re.compile(r'\s*<([^>]*)>')


def calculate(text):
    # Only numbers and operators get to eval. Python does not accept decimal numbers with zeros in front.
    if not re.fullmatch(r'[-+*/()~\s\da-fA-FxX]+', text):
        raise ValueError(f'no expression: {text}')
    return eval(re.sub(r'\b0+(\d)', r'\1', text.strip()).replace('/', '//'), {'__builtins__': {}})


def numbers(text):
    return [calculate(x) for x in re.split('[,;]', text)]


def logarithm(n):
    return {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5}[n]


def stride(n):
    return logarithm(n) + 1 if n else 0


class Operand:
    def __init__(self, file, register=0, byte=0, type=None, region=None):
        self.file, self.register, self.byte, self.type, self.region = file, register, byte, type, region
        self.scalar = False  # With a subregister but without a region, which means a single value
        self.value = 0  # For immediate operands
        self.address = None  # For indirect ones: the subregister of a0, and the offset
        self.negative = self.absolute = False

    def place(self):
        if self.address:
            return 1 << 15 | self.address[0] << 10 | self.address[1] & 0x3ff
        return self.register << 5 | self.byte

    def as_destination(self):
        """The first half of the second word"""
        step = stride(self.region[0] if self.region else 1)
        return step << 29 | self.place() << 16 | TYPES[self.type] << 2 | self.file

    def as_source(self, channels):
        """The third or the fourth word"""
        if self.file == IMMEDIATE:
            # The chip expects numbers with 16 bits in both halves.
            return (self.value & 0xffff) * 0x10001 if self.type in ('w', 'uw') else self.value & 0xffffffff
        accumulator = (self.file, self.register) == REGISTERS['acc']
        if self.region:
            *rows, width, horizontal = self.region
            # Without a vertical stride, each row has its own address subregister.
            vertical = stride(rows[0]) if rows else 15
        elif self.scalar or channels == 1 and not accumulator:
            vertical, width, horizontal = 0, 1, 0
        else:
            # As many values without gaps as fit into a register and into a region. The accumulator is an exception in
            # intel-gen4asm: 16 of its values are two rows of eight, and a single one is a region as well.
            width = min(channels, REGISTER_BYTES // SIZES[self.type], 16)
            if accumulator and channels == 16:
                width = 8
            vertical, horizontal = stride(width), 1
        return (vertical << 21 | logarithm(width) << 18 | stride(horizontal) << 16 |
                self.negative << 14 | self.absolute << 13 | self.place())


def unroll(lines):
    """Separates instructions that a macro put into one line, and repeats the contents of the loops."""
    lines = [part.strip() for line in lines for part in line.split('\\n')]
    lines = iter([line for line in lines if line])
    for line in lines:
        if not line.startswith('$for'):
            yield line
            continue
        # A loop has one or several counters, but only the first one has a limit. The instructions call them %1, %2, ...
        first, limit, step = re.fullmatch(r'\$for\s*\((.*);\s*<(.*);(.*)\)\s*\{', line).groups()
        counters, limit, step = numbers(first), calculate(limit), numbers(step)
        body = list(iter(lambda: next(lines), '}'))
        while counters[0] < limit:
            # Parentheses keep a sign apart from an operator before it.
            values = [f'({n})' if n < 0 else str(n) for n in counters]
            for line in body:
                yield re.sub(r'%(\d)', lambda m: values[int(m[1]) - 1], line)
            counters = [a + b for a, b in zip(counters, step)]


class Assembler:
    def __init__(self, lines, aligned):
        """Assembles the lines. The code at the aligned labels begins at a multiple of 64 bytes, because the chip cannot
        start a thread elsewhere."""
        self.labels = {}  # The number of the instruction behind each one
        self.declared = {}
        self.channels = 8
        self.type = 'ud'

        # Every instruction takes 16 bytes, so all places are known before any of them is encoded.
        statements = []
        count = 0
        for line in unroll(lines):
            label = re.match(r'(\w+):\s*', line)
            if label:
                if label[1] in aligned:
                    count = (count + 3) & ~3
                if label[1] in self.labels:
                    raise SystemExit(f'the label {label[1]} exists twice')
                self.labels[label[1]] = count
                line = line[label.end():]
            if line:
                statements.append((count, line))
                count += not line.startswith('.')

        self.code = [(0, 0, 0, 0)] * count  # What fills the gaps never runs.
        for at, line in statements:
            try:
                if line.startswith('.'):
                    self.directive(line)
                else:
                    self.code[at] = self.instruction(at, line)
            except (AttributeError, IndexError, KeyError, TypeError, ValueError) as error:
                raise SystemExit(f'cannot assemble {line}: {error!r}') from error

    def directive(self, line):
        """The others are about the kernels as such, which only matters to other assemblers."""
        name, rest = re.fullmatch(r'(\.\w+)\s*(.*)', line).groups()
        if name == '.default_execution_size':
            self.channels = calculate(rest)
        elif name == '.default_register_type':
            self.type = rest.strip().lstrip(':')
        elif name == '.declare':
            name, rest = rest.split(None, 1)
            fields = dict(re.findall(r'(\w+)=(<[^>]*>|\S+)', rest))
            source, destination = [numbers(fields[f][1:-1]) if f in fields else None
                                   for f in ('SrcRegion', 'DstRegion')]
            base = re.fullmatch(r'([rm])(\d+)(?:\.(\d+))?', fields['Base'])
            size = int(fields['ElementSize'])
            byte = int(base[2]) * REGISTER_BYTES + int(base[3] or 0) * size
            self.declared[name] = REGISTERS[base[1]][0], byte, size, fields['Type'], source, destination

    def operand(self, text, destination=False):
        """Reads the operand at the start of the text. Returns it and the rest."""
        sign = re.match(r'(-(?!\s*[\d(]))?\s*(\(abs\))?\s*', text)
        text = text[sign.end():]
        if m := NUMBER.match(text):
            o = Operand(IMMEDIATE, type=m[2] or 'd')
            o.value = calculate(m[1])
            return o, text[m.end():].strip()

        if m := INDIRECT.match(text):
            o = Operand(GENERAL)
            o.address = int(m[1]), calculate(m[2] or '0')
        elif m := REGISTER.match(text):
            file, first = REGISTERS[m[1]]
            o = Operand(file, first + int(m[2] or 0), int(m[3] or 0))
            o.scalar = m[3] is not None
        else:
            # A declared name can have an index of registers and one of elements behind it.
            m = DECLARED.match(text)
            file, byte, size, type, source_region, destination_region = self.declared[m[1]]
            registers, elements = (numbers(m[2] or '0') + [0])[:2]
            byte += registers * REGISTER_BYTES + elements * size
            o = Operand(file, byte // REGISTER_BYTES, byte % REGISTER_BYTES, type,
                        destination_region if destination else source_region)
        declared = o.type is not None
        o.negative, o.absolute = bool(sign[1]), bool(sign[2])
        text = text[m.end():]

        if m := REGION.match(text):
            o.region = numbers(m[1])
            text = text[m.end():]
        if m := re.match(r'\s*:(\w+)', text):
            o.type = m[1]
            text = text[m.end():]
        o.type = o.type or self.type
        # The sources count subregisters in units of the type.
        if not declared:
            o.byte *= SIZES[o.type]
        return o, text.strip()

    def instruction(self, at, line):
        line = re.sub(r'\b(\w+)_IP\b', lambda m: str(self.labels[m[1]]), line)
        m = INSTRUCTION.fullmatch(line)
        name, rest = m['name'], m['operands']
        control = OPCODES[name]
        if name == 'nop':
            return control, 0, 0, 0
        if name == 'endif':
            return control | THREAD_SWITCH, Operand(ARCHITECTURE, type='ud').as_destination(), 0, 0

        for option in (m['options'] or '').split(','):
            control |= OPTIONS[option.strip()] if option else 0
        if m['saturate']:
            control |= SATURATE
        if m['condition']:
            control |= CONDITIONS[m['condition']] << 24
        if m['tested']:
            control |= PREDICATES[m['channels']] << 16 | bool(m['inverse']) << 20
        # An instruction has only one field for the flag register that it tests and writes.
        flags = {int(f) for f in (m['tested'], m['written']) if f}
        if len(flags) > 1:
            raise ValueError('two flag registers')
        flag = max(flags, default=0) << 25

        pointer = Operand(*REGISTERS['ip'], type='ud')
        pointer.scalar = True
        channels = int(m['size'] or self.channels)
        if name == 'wait':
            # The register is both what the thread waits for and what it changes. intel-gen4asm ignores the type.
            channels = 1
            source = self.operand(rest)[0]
            source.type = 'd'
            destination, sources = source, [source]
        elif name == 'jmpi':
            # The distance to a label counts from the next instruction. A register can have it, too.
            channels = 1
            control |= NO_MASK
            if rest in self.labels:
                rest = str(self.labels[rest] - at - 1)
            destination, sources = pointer, [pointer, self.operand(rest)[0]]
        elif name in ('if', 'else'):
            # The upper half says how many entries to take from the mask stack.
            channels = int(m['size'] or 16)
            control |= THREAD_SWITCH
            distance = Operand(IMMEDIATE, type='d')
            distance.value = self.labels[rest] - at & 0xffff | (name == 'else') << 16
            destination, sources = pointer, [pointer, distance]
        else:
            destination, rest = self.operand(rest, True)
            if name == 'send':
                # The first register of the message takes the place of the condition. What the message is about comes
                # from the second source, which is a number or a0.0.
                message, rest = re.match(r'm(\d+)\s+(.*)', rest).groups()
                control |= int(message) << 24
            elif not control & (COMPRESSED | SECOND_HALF):
                # Only a compressed instruction can write two registers.
                step = destination.region[0] if destination.region else 1
                if SIZES[destination.type] * channels * step > REGISTER_BYTES:
                    control |= COMPRESSED
            sources = []
            while rest:
                source, rest = self.operand(rest)
                sources.append(source)

        control |= logarithm(channels) << 21
        operands = destination.as_destination()
        for i, source in enumerate(sources):
            operands |= (TYPES[source.type] << 2 | source.file) << 5 + 5 * i
        words = [source.as_source(channels) for source in sources]
        if len(words) == 1:
            # The last word is the only one with room for a number.
            words = [0] + words if sources[0].file == IMMEDIATE else words + [0]
        return control, operands, words[0] | flag, words[1]


# ---- Header ----

# The name of each program in the header, and its label in the sources
PROGRAMS = {
    'INTRA_16X16': 'INTRA_16x16',
    'INTRA_8X8': 'INTRA_8x8',
    'INTRA_4X4': 'INTRA_4x4',
    'INTRA_PCM': 'INTRA_PCM',
    'FRAME_MB': 'FRAME_MB',
    'FIELD_MB': 'FIELD_MB',
    'MBAFF_MB': 'MBAFF_MB',
    'SCOREBOARD': 'SCOREBOARD',
    'SCOREBOARD_MBAFF': 'SCOREBOARD_MBAFF',
}
PROGRAMS |= {f'EDGES_{structure}_{plane}_{thread}': f'AVC_ILDB_{thread}_{plane}_ILDB_{structure}'
             for structure in ('FRAME', 'FIELD', 'MBAFF') for plane in ('Y', 'UV') for thread in ('ROOT', 'CHILD')}

# Programs that the Direct3D driver does not use. They stay, since AllAVC.asm has them between the others.
UNUSED_PROGRAMS = ['BSDRESET', 'DCRESETDUMMY']

HEADER = '''\
/* SPDX-License-Identifier: MIT */
/* Written by h264_programs.py. Do not edit.
 *
 * The programs that draw H.264 on the 4 series, assembled from src/shaders/h264 of Intel's VA-API driver
 * (https://github.com/intel/intel-vaapi-driver, commit fd727a4e). They have this notice:
 *
%(notice)s
 */
#pragma once
#include <stdint.h>

/* Where each program begins, in bytes */
enum {
%(programs)s
};

/* Constants of the programs for intra prediction: where the code of each prediction mode is, relative to the first one,
 * and numbers that the calculations need. The layout is struct intra_kernel_header of i965_media_h264.c. */
static const uint8_t h264_intra_constants[64] = {
%(constants)s
};

static const uint32_t h264_programs[][4] = {
%(code)s
};
'''


def intra_constants(labels):
    """The same bytes as intra_kernel_header_gen4 in i965_media_h264.c, but with the places in this machine code"""
    def modes(prefix, names):
        places = [labels[prefix + name] for name in names.split()]
        return [place - places[0] for place in places]

    def words(*values):
        return b''.join(value.to_bytes(4, 'little') for value in values)

    blocks = 'VERTICAL HORIZONTAL DC DIAG_DOWN_LEFT DIAG_DOWN_RIGHT VERT_RIGHT HOR_DOWN VERT_LEFT HOR_UP'
    constants = [
        *modes('INTRA_4X4_', blocks), 0,
        0xfc, 0xff,  # Where the samples above a block begin: -4 horizontally, and -1 vertically
        *modes('INTRA_8X8_', blocks), 0,
        0x01, 0x00,  # Offsets for reversing the order of the samples in a block of 8x8
        *modes('INTRA_16x16_', 'VERTICAL HORIZONTAL DC PLANE'),
        *modes('INTRA_', 'CHROMA_DC CHROMA_HORIZONTAL CHROMA_VERTICAL Chroma_PLANE'),
        *words(0xfcfbfaf9, 0x00fffefd, 0x04030201, 0x08070605),  # The factors from -7 to 8 of the plane prediction
        *words(0x18100800),  # Shift counts for reversing the order of four samples
        *words(0x00020406),  # Offsets for reversing the order of the samples in a block of 4x4
        # How far the first prediction for 4x4 samples is from the place behind each of the four jumps to one
        *[labels['intra_Pred_4x4_Y'] - labels[f'ADD_ERROR_SB{i}'] for i in range(4)],
    ]
    return bytes(constants)  # Fails if a distance does not fit into its byte.


def notice(path):
    """Returns the copyright and the licenses at the top of a source file, the present and the original one."""
    text = path.read_text(encoding='utf-8')
    text = text[text.index(' * Copyright'):text.index('*/')]
    return '\n'.join(line.rstrip() for line in text.split('\n')).rstrip(' *\n')


def main():
    parser = argparse.ArgumentParser(description='Writes the programs that draw H.264 on the 4 series.')
    parser.add_argument('driver', type=pathlib.Path, help='checkout of intel-vaapi-driver at commit fd727a4e')
    parser.add_argument('header', type=pathlib.Path, help='file to write')
    arguments = parser.parse_args()

    sources = arguments.driver / 'src' / 'shaders' / 'h264'
    lines = Preprocessor([sources / 'mc', sources / 'ildb'], ['DEV_CTG']).read('AllAVC.asm')
    assembler = Assembler(lines, {*PROGRAMS.values(), *UNUSED_PROGRAMS})
    constants = intra_constants(assembler.labels)
    header = HEADER % {
        'notice': notice(sources / 'mc' / 'AllAVC.asm'),
        'programs': '\n'.join(f'   H264_{name} = {assembler.labels[label] * 16},' for name, label in PROGRAMS.items()),
        'constants': '\n'.join('   ' + ' '.join(f'0x{x:02x},' for x in constants[i:i + 16])
                               for i in range(0, len(constants), 16)),
        'code': '\n'.join('   {0x%08x, 0x%08x, 0x%08x, 0x%08x},' % words for words in assembler.code),
    }
    # Written at the end, so that an error leaves the old header as it is.
    with open(arguments.header, 'w', encoding='utf-8', newline='\n') as f:
        f.write(header)


if __name__ == '__main__':
    main()
