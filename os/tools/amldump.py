#!/usr/bin/env python3
"""amldump.py -- read ACPI AML tables (DSDT, SSDTs) on the PC, without iasl.

    python3 tools/amldump.py DSDT.aml SSDT1.aml ... [--find NAME ...] [--ns] [--all]

Pass 1 walks every table for the namespace (devices, methods with their argument
counts, names, regions); pass 2 decodes each table into ASL-like text.  --find
prints only the objects whose path ends in one of the names (and their whole
body), --ns lists the namespace, --all prints everything.  --refs NAME lists
the paths whose body mentions NAME.  Unknown opcodes print as ??xx and the
parser goes on after the enclosing package.  It is a reading aid: the parse
follows the ACPI 6 grammar, the text only looks like ASL.
"""
import sys, struct

SPACES = {0: 'SystemMemory', 1: 'SystemIO', 2: 'PCI_Config', 3: 'EmbeddedControl', 4: 'SMBus',
          5: 'SystemCMOS', 6: 'PciBarTarget', 7: 'IPMI', 8: 'GeneralPurposeIO', 9: 'GenericSerialBus',
          10: 'PCC'}
ACC = ['AnyAcc', 'ByteAcc', 'WordAcc', 'DWordAcc', 'QWordAcc', 'BufferAcc']
UPD = ['Preserve', 'WriteAsOnes', 'WriteAsZeros']

BIN2 = {0x72: 'Add', 0x73: 'Concatenate', 0x74: 'Subtract', 0x77: 'Multiply', 0x79: 'ShiftLeft',
        0x7A: 'ShiftRight', 0x7B: 'And', 0x7C: 'NAnd', 0x7D: 'Or', 0x7E: 'NOr', 0x7F: 'Xor',
        0x84: 'ConcatenateResTemplate', 0x85: 'Mod', 0x88: 'Index'}
LOG2 = {0x90: 'LAnd', 0x91: 'LOr', 0x93: 'LEqual', 0x94: 'LGreater', 0x95: 'LLess'}
UN1T = {0x80: 'Not', 0x81: 'FindSetLeftBit', 0x82: 'FindSetRightBit', 0x96: 'ToBuffer',
        0x97: 'ToDecimalString', 0x98: 'ToHexString', 0x99: 'ToInteger', 0x5B28: 'FromBCD',
        0x5B29: 'ToBCD'}


class Table:
    def __init__(self, name, data):
        self.name, self.d = name, data


class Ns:
    """path -> (kind, argc).  Paths are like \\_SB_.PCI0.RP01"""
    def __init__(self):
        self.o = {'\\': ('Scope', 0)}

    def add(self, path, kind, argc=0):
        if path not in self.o or kind not in ('Scope', 'External'):
            if path in self.o and kind == 'External':
                return
            self.o[path] = (kind, argc)

    def resolve(self, scope, ns):
        """ns: a parsed name string (the text form).  The full path, or None."""
        p = absolute(scope, ns)
        if p is not None:
            return p if p in self.o else None
        # a single NameSeg: search scope, then its parents
        s = scope
        while True:
            c = (s + '.' + ns) if s != '\\' else '\\' + ns
            if c in self.o:
                return c
            if s == '\\':
                return None
            s = parent(s)


def parent(p):
    if p == '\\':
        return '\\'
    i = p.rfind('.')
    return p[:i] if i > 0 else '\\'


def absolute(scope, ns):
    """The full path for a name with a prefix or several segments; None for a plain NameSeg."""
    if ns.startswith('\\'):
        return '\\' + ns[1:] if len(ns) > 1 else '\\'
    up = 0
    while ns.startswith('^'):
        up += 1
        ns = ns[1:]
    if up == 0 and '.' not in ns:
        return None
    s = scope
    for _ in range(up):
        s = parent(s)
    if not ns:
        return s
    return (s + '.' + ns) if s != '\\' else '\\' + ns


class Bad(Exception):
    pass


class P:
    """One table's parser.  mode 1: namespace only (methods skipped); mode 2: decode."""
    def __init__(self, t, ns, mode, out):
        self.d, self.ns, self.mode, self.out, self.t = t.d, ns, mode, out, t
        self.unknown = 0

    def u8(self, i):
        if i >= len(self.d):
            raise Bad('past the end')
        return self.d[i]

    def pkglen(self, i):
        b = self.u8(i)
        n = b >> 6
        if n == 0:
            return b & 0x3F, i + 1
        v = b & 0x0F
        for k in range(n):
            v |= self.u8(i + 1 + k) << (4 + 8 * k)
        return v, i + 1 + n

    def nameseg(self, i):
        s = bytes(self.d[i:i + 4]).decode('latin-1')
        return s, i + 4

    def namestring(self, i):
        pre = ''
        if self.u8(i) == 0x5C:
            pre, i = '\\', i + 1
        else:
            while self.u8(i) == 0x5E:
                pre, i = pre + '^', i + 1
        b = self.u8(i)
        if b == 0x00:
            return pre, i + 1
        if b == 0x2E:
            a, i2 = self.nameseg(i + 1)
            c, i3 = self.nameseg(i2)
            return pre + a + '.' + c, i3
        if b == 0x2F:
            n = self.u8(i + 1)
            segs, j = [], i + 2
            for _ in range(n):
                s, j = self.nameseg(j)
                segs.append(s)
            return pre + '.'.join(segs), j
        s, j = self.nameseg(i)
        return pre + s, j

    @staticmethod
    def is_lead(b):
        return b == 0x5C or b == 0x5E or b == 0x2E or b == 0x2F or b == 0x5F or 0x41 <= b <= 0x5A

    def path_of(self, scope, ns):
        p = absolute(scope, ns)
        return p if p is not None else ((scope + '.' + ns) if scope != '\\' else '\\' + ns)

    # ---- term lists -------------------------------------------------------------
    def termlist(self, i, end, scope, ind):
        while i < end:
            try:
                i = self.term(i, end, scope, ind)
            except Bad as e:
                self.emit(ind, '/* parse error at %x: %s; skipped to %x */' % (i, e, end))
                self.unknown += 1
                return end
        return i

    def emit(self, ind, s):
        if self.mode == 2:
            self.out.append(('    ' * ind) + s)

    def block(self, i, scope, ind, head, newscope):
        start = i
        ln, j = self.pkglen(i)
        end = start + ln
        return j, end

    def term(self, i, end, scope, ind):
        op = self.u8(i)
        if op == 0x10:  # Scope
            j, e = self.block(i + 1, scope, ind, None, None)
            ns, j = self.namestring(j)
            path = self.path_of(scope, ns)
            self.ns.add(path, 'Scope')
            self.emit(ind, 'Scope (%s) {  // %s' % (ns, path))
            self.termlist(j, e, path, ind + 1)
            self.emit(ind, '}')
            return e
        if op == 0x14:  # Method
            j, e = self.block(i + 1, scope, ind, None, None)
            ns, j = self.namestring(j)
            flags = self.u8(j)
            j += 1
            path = self.path_of(scope, ns)
            argc = flags & 7
            self.ns.add(path, 'Method', argc)
            if self.mode == 2:
                self.emit(ind, 'Method (%s, %d%s%s) {  // %s' % (ns, argc, ', Serialized' if flags & 8 else '',
                                                               ', Sync=%d' % (flags >> 4) if flags >> 4 else '', path))
                self.termlist(j, e, path, ind + 1)
                self.emit(ind, '}')
            return e
        if op == 0x08:  # Name
            ns, j = self.namestring(i + 1)
            path = self.path_of(scope, ns)
            self.ns.add(path, 'Name')
            v, j = self.expr(j, scope)
            self.emit(ind, 'Name (%s, %s)' % (ns, v))
            return j
        if op == 0x06:  # Alias
            a, j = self.namestring(i + 1)
            b, j = self.namestring(j)
            self.ns.add(self.path_of(scope, b), 'Alias')
            self.emit(ind, 'Alias (%s, %s)' % (a, b))
            return j
        if op == 0x15:  # External
            ns, j = self.namestring(i + 1)
            ty, argc = self.u8(j), self.u8(j + 1)
            path = self.path_of(scope, ns)
            self.ns.add(path, 'Method' if ty == 8 else 'External', argc if ty == 8 else 0)
            self.emit(ind, 'External (%s, type %d, args %d)' % (ns, ty, argc))
            return j + 2
        if op == 0xA0 or op == 0xA2:  # If / While
            j, e = self.block(i + 1, scope, ind, None, None)
            c, j = self.expr(j, scope)
            self.emit(ind, '%s (%s) {' % ('If' if op == 0xA0 else 'While', c))
            self.termlist(j, e, scope, ind + 1)
            self.emit(ind, '}')
            return e
        if op == 0xA1:  # Else
            j, e = self.block(i + 1, scope, ind, None, None)
            self.emit(ind, 'Else {')
            self.termlist(j, e, scope, ind + 1)
            self.emit(ind, '}')
            return e
        if op == 0x5B:
            x = self.u8(i + 1)
            if x == 0x82 or x == 0x85:  # Device, ThermalZone
                j, e = self.block(i + 2, scope, ind, None, None)
                ns, j = self.namestring(j)
                path = self.path_of(scope, ns)
                self.ns.add(path, 'Device' if x == 0x82 else 'ThermalZone')
                self.emit(ind, '%s (%s) {  // %s' % ('Device' if x == 0x82 else 'ThermalZone', ns, path))
                self.termlist(j, e, path, ind + 1)
                self.emit(ind, '}')
                return e
            if x == 0x83:  # Processor
                j, e = self.block(i + 2, scope, ind, None, None)
                ns, j = self.namestring(j)
                pid, pblk, plen = self.u8(j), struct.unpack_from('<I', self.d, j + 1)[0], self.u8(j + 5)
                path = self.path_of(scope, ns)
                self.ns.add(path, 'Processor')
                self.emit(ind, 'Processor (%s, %d, 0x%x, %d) {  // %s' % (ns, pid, pblk, plen, path))
                self.termlist(j + 6, e, path, ind + 1)
                self.emit(ind, '}')
                return e
            if x == 0x84:  # PowerResource
                j, e = self.block(i + 2, scope, ind, None, None)
                ns, j = self.namestring(j)
                lvl, order = self.u8(j), struct.unpack_from('<H', self.d, j + 1)[0]
                path = self.path_of(scope, ns)
                self.ns.add(path, 'PowerResource')
                self.emit(ind, 'PowerResource (%s, %d, %d) {  // %s' % (ns, lvl, order, path))
                self.termlist(j + 3, e, path, ind + 1)
                self.emit(ind, '}')
                return e
            if x == 0x80:  # OperationRegion
                ns, j = self.namestring(i + 2)
                sp = self.u8(j)
                a, j = self.expr(j + 1, scope)
                l, j = self.expr(j, scope)
                self.ns.add(self.path_of(scope, ns), 'Region')
                self.emit(ind, 'OperationRegion (%s, %s, %s, %s)' % (ns, SPACES.get(sp, '0x%x' % sp), a, l))
                return j
            if x in (0x81, 0x86, 0x87):  # Field, IndexField, BankField
                j, e = self.block(i + 2, scope, ind, None, None)
                if x == 0x81:
                    r, j = self.namestring(j)
                    head = 'Field (%s' % r
                elif x == 0x86:
                    r, j = self.namestring(j)
                    d2, j = self.namestring(j)
                    head = 'IndexField (%s, %s' % (r, d2)
                else:
                    r, j = self.namestring(j)
                    b, j = self.namestring(j)
                    v, j = self.expr(j, scope)
                    head = 'BankField (%s, %s, %s' % (r, b, v)
                fl = self.u8(j)
                j += 1
                self.emit(ind, '%s, %s, %s, %s) {' % (head, ACC[fl & 15] if (fl & 15) < 6 else 'acc%d' % (fl & 15),
                                                      'Lock' if fl & 0x10 else 'NoLock', UPD[(fl >> 5) & 3]
                                                      if ((fl >> 5) & 3) < 3 else 'upd3'))
                self.fieldlist(j, e, scope, ind + 1)
                self.emit(ind, '}')
                return e
            if x == 0x01:  # Mutex
                ns, j = self.namestring(i + 2)
                self.ns.add(self.path_of(scope, ns), 'Mutex')
                self.emit(ind, 'Mutex (%s, %d)' % (ns, self.u8(j)))
                return j + 1
            if x == 0x02:  # Event
                ns, j = self.namestring(i + 2)
                self.ns.add(self.path_of(scope, ns), 'Event')
                self.emit(ind, 'Event (%s)' % ns)
                return j
            if x == 0x88:  # DataTableRegion
                ns, j = self.namestring(i + 2)
                a, j = self.expr(j, scope)
                b, j = self.expr(j, scope)
                c, j = self.expr(j, scope)
                self.ns.add(self.path_of(scope, ns), 'Region')
                self.emit(ind, 'DataTableRegion (%s, %s, %s, %s)' % (ns, a, b, c))
                return j
        # any other: a statement / expression
        s, j = self.expr(i, scope, stmt=True)
        self.emit(ind, s)
        return j

    def fieldlist(self, i, end, scope, ind):
        bit = 0
        while i < end:
            b = self.u8(i)
            if b == 0x00:  # ReservedField
                n, i = self.pkglen(i + 1)
                bit += n
                self.emit(ind, 'Offset (0x%x),  // bit %d' % (bit // 8, bit) if bit % 8 == 0 else ', %d' % n)
            elif b == 0x01:  # AccessField
                self.emit(ind, 'AccessAs (%s, 0x%x)' % (ACC[self.u8(i + 1) & 15] if (self.u8(i + 1) & 15) < 6
                                                       else self.u8(i + 1), self.u8(i + 2)))
                i += 3
            elif b == 0x02:  # ConnectField
                self.emit(ind, 'Connection (...)')
                if self.u8(i + 1) == 0x11:
                    ln, j = self.pkglen(i + 2)
                    i = i + 2 + ln
                else:
                    _, i = self.namestring(i + 1)
            elif b == 0x03:  # ExtendedAccessField
                self.emit(ind, 'AccessAs (extended)')
                i += 4
            else:
                s, i = self.nameseg(i)
                n, i = self.pkglen(i)
                self.ns.add(self.path_of(scope, s), 'Field')
                self.emit(ind, '%s, %d,  // bit %d (byte 0x%x.%d)' % (s, n, bit, bit // 8, bit % 8))
                bit += n

    # ---- expressions ------------------------------------------------------------
    def target(self, i, scope):
        if self.u8(i) == 0x00:
            return None, i + 1
        return self.expr(i, scope)

    def store_form(self, name, args, tgt):
        s = '%s (%s)' % (name, ', '.join(args))
        if tgt:
            return '%s (%s, %s)' % (name, ', '.join(args), tgt)
        return s

    def expr(self, i, scope, stmt=False):
        op = self.u8(i)
        if op == 0x00:
            return 'Zero', i + 1
        if op == 0x01:
            return 'One', i + 1
        if op == 0xFF:
            return 'Ones', i + 1
        if op == 0x0A:
            return '0x%x' % self.u8(i + 1), i + 2
        if op == 0x0B:
            return '0x%x' % struct.unpack_from('<H', self.d, i + 1)[0], i + 3
        if op == 0x0C:
            return '0x%x' % struct.unpack_from('<I', self.d, i + 1)[0], i + 5
        if op == 0x0E:
            return '0x%x' % struct.unpack_from('<Q', self.d, i + 1)[0], i + 9
        if op == 0x0D:
            j = i + 1
            while self.u8(j):
                j += 1
            return '"%s"' % bytes(self.d[i + 1:j]).decode('latin-1'), j + 1
        if 0x60 <= op <= 0x67:
            return 'Local%d' % (op - 0x60), i + 1
        if 0x68 <= op <= 0x6E:
            return 'Arg%d' % (op - 0x68), i + 1
        if op == 0x11:  # Buffer
            start = i + 1
            ln, j = self.pkglen(start)
            e = start + ln
            n, j = self.expr(j, scope)
            data = bytes(self.d[j:e])
            show = ' '.join('%02x' % c for c in data[:24]) + (' ...' if len(data) > 24 else '')
            return 'Buffer (%s) {%s}' % (n, show), e
        if op == 0x12 or op == 0x13:  # Package, VarPackage
            start = i + 1
            ln, j = self.pkglen(start)
            e = start + ln
            if op == 0x12:
                n = '%d' % self.u8(j)
                j += 1
            else:
                n, j = self.expr(j, scope)
            items = []
            while j < e:
                try:
                    v, j = self.pkgelem(j, scope)
                except Bad as ex:
                    items.append('/* %s */' % ex)
                    break
                items.append(v)
            return 'Package (%s) {%s}' % (n, ', '.join(items)), e
        if op == 0x70:  # Store
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            return 'Store (%s, %s)' % (a, b), j
        if op in BIN2:
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            t, j = self.target(j, scope)
            return self.store_form(BIN2[op], [a, b], t), j
        if op in LOG2:
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            return '%s (%s, %s)' % (LOG2[op], a, b), j
        if op == 0x92:  # LNot, LNotEqual, ...
            nx = self.u8(i + 1)
            if nx in (0x93, 0x94, 0x95):
                a, j = self.expr(i + 2, scope)
                b, j = self.expr(j, scope)
                return '%s (%s, %s)' % ({0x93: 'LNotEqual', 0x94: 'LLessEqual', 0x95: 'LGreaterEqual'}[nx], a, b), j
            a, j = self.expr(i + 1, scope)
            return 'LNot (%s)' % a, j
        if op in UN1T:
            a, j = self.expr(i + 1, scope)
            t, j = self.target(j, scope)
            return self.store_form(UN1T[op], [a], t), j
        if op == 0x9C:  # ToString
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            t, j = self.target(j, scope)
            return self.store_form('ToString', [a, b], t), j
        if op == 0x75 or op == 0x76:
            a, j = self.expr(i + 1, scope)
            return '%s (%s)' % ('Increment' if op == 0x75 else 'Decrement', a), j
        if op == 0x78:  # Divide
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            r, j = self.target(j, scope)
            q, j = self.target(j, scope)
            return 'Divide (%s, %s, %s, %s)' % (a, b, r or '', q or ''), j
        if op == 0x71:
            a, j = self.expr(i + 1, scope)
            return 'RefOf (%s)' % a, j
        if op == 0x83:
            a, j = self.expr(i + 1, scope)
            return 'DerefOf (%s)' % a, j
        if op == 0x87:
            a, j = self.expr(i + 1, scope)
            return 'SizeOf (%s)' % a, j
        if op == 0x8E:
            a, j = self.expr(i + 1, scope)
            return 'ObjectType (%s)' % a, j
        if op == 0x86:
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            return 'Notify (%s, %s)' % (a, b), j
        if op == 0x89:  # Match
            a, j = self.expr(i + 1, scope)
            o1 = self.u8(j)
            b, j = self.expr(j + 1, scope)
            o2 = self.u8(j)
            c, j = self.expr(j + 1, scope)
            d, j = self.expr(j, scope)
            return 'Match (%s, %d, %s, %d, %s, %s)' % (a, o1, b, o2, c, d), j
        if op in (0x8A, 0x8B, 0x8C, 0x8D, 0x8F):
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            ns, j = self.namestring(j)
            self.ns.add(self.path_of(scope, ns), 'BufferField')
            nm = {0x8A: 'CreateDWordField', 0x8B: 'CreateWordField', 0x8C: 'CreateByteField',
                  0x8D: 'CreateBitField', 0x8F: 'CreateQWordField'}[op]
            return '%s (%s, %s, %s)' % (nm, a, b, ns), j
        if op == 0x9D:  # CopyObject
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            return 'CopyObject (%s, %s)' % (a, b), j
        if op == 0x9E:  # Mid
            a, j = self.expr(i + 1, scope)
            b, j = self.expr(j, scope)
            c, j = self.expr(j, scope)
            t, j = self.target(j, scope)
            return self.store_form('Mid', [a, b, c], t), j
        if op == 0xA4:
            a, j = self.expr(i + 1, scope)
            return 'Return (%s)' % a, j
        if op == 0xA5:
            return 'Break', i + 1
        if op == 0x9F:
            return 'Continue', i + 1
        if op == 0xA3:
            return 'Noop', i + 1
        if op == 0xCC:
            return 'BreakPoint', i + 1
        if op == 0x5B:
            x = self.u8(i + 1)
            if x == 0x30:
                return 'Revision', i + 2
            if x == 0x31:
                return 'Debug', i + 2
            if x == 0x33:
                return 'Timer', i + 2
            if x == 0x12:  # CondRefOf
                a, j = self.nameref(i + 2, scope, call=False)
                t, j = self.target(j, scope)
                return self.store_form('CondRefOf', [a], t), j
            if x == 0x13:  # CreateField
                a, j = self.expr(i + 2, scope)
                b, j = self.expr(j, scope)
                c, j = self.expr(j, scope)
                ns, j = self.namestring(j)
                self.ns.add(self.path_of(scope, ns), 'BufferField')
                return 'CreateField (%s, %s, %s, %s)' % (a, b, c, ns), j
            if x == 0x21 or x == 0x22:
                a, j = self.expr(i + 2, scope)
                return '%s (%s)' % ('Stall' if x == 0x21 else 'Sleep', a), j
            if x == 0x23:  # Acquire
                a, j = self.expr(i + 2, scope)
                return 'Acquire (%s, 0x%x)' % (a, struct.unpack_from('<H', self.d, j)[0]), j + 2
            if x == 0x27 or x == 0x24 or x == 0x26:
                a, j = self.expr(i + 2, scope)
                return '%s (%s)' % ({0x27: 'Release', 0x24: 'Signal', 0x26: 'Reset'}[x], a), j
            if x == 0x25:
                a, j = self.expr(i + 2, scope)
                b, j = self.expr(j, scope)
                return 'Wait (%s, %s)' % (a, b), j
            if x in (0x28, 0x29):
                a, j = self.expr(i + 2, scope)
                t, j = self.target(j, scope)
                return self.store_form(UN1T[0x5B00 | x], [a], t), j
            if x == 0x32:  # Fatal
                b, j = self.expr(i + 7, scope)
                return 'Fatal (...)', j
            if x == 0x20:  # Load
                a, j = self.expr(i + 2, scope)
                t, j = self.target(j, scope)
                return 'Load (%s, %s)' % (a, t), j
            if x == 0x1F:  # LoadTable
                args = []
                j = i + 2
                for _ in range(6):
                    a, j = self.expr(j, scope)
                    args.append(a)
                return 'LoadTable (%s)' % ', '.join(args), j
            if x == 0x2A:
                a, j = self.expr(i + 2, scope)
                return 'Unload (%s)' % a, j
            # a definition inside a method body
            if x in (0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x01, 0x02, 0x88):
                sub = []
                save, self.out = self.out, sub
                j = self.term(i, len(self.d), scope, 0)
                self.out = save
                return '\n'.join(sub) if sub else '(definition)', j
            raise Bad('unknown opcode 5b %02x' % x)
        if op in (0x08, 0x10, 0x14, 0xA0, 0xA1, 0xA2, 0x06, 0x15):
            sub = []
            save, self.out = self.out, sub
            j = self.term(i, len(self.d), scope, 0)
            self.out = save
            return '\n'.join(sub), j
        if self.is_lead(op):
            return self.nameref(i, scope, call=True)
        raise Bad('unknown opcode %02x' % op)

    def pkgelem(self, i, scope):
        op = self.u8(i)
        if self.is_lead(op):  # names in packages are references, never calls
            ns, j = self.namestring(i)
            return ns, j
        return self.expr(i, scope)

    def nameref(self, i, scope, call=True):
        ns, j = self.namestring(i)
        if not call:
            return ns, j
        p = self.ns.resolve(scope, ns)
        if p and self.ns.o[p][0] == 'Method':
            argc = self.ns.o[p][1]
            args = []
            for _ in range(argc):
                a, j = self.expr(j, scope)
                args.append(a)
            return '%s (%s)' % (ns, ', '.join(args)), j
        return ns, j


def load(paths):
    ts = []
    for p in paths:
        d = open(p, 'rb').read()
        if len(d) >= 36 and d[0:4] in (b'DSDT', b'SSDT'):
            ts.append(Table(p, d))
    ts.sort(key=lambda t: 0 if t.d[0:4] == b'DSDT' else 1)
    ns = Ns()
    for t in ts:  # pass 1, twice: methods defined later in a table or in an SSDT
        for _ in range(2):
            P(t, ns, 1, []).termlist(36, len(t.d), '\\', 0)
    return ts, ns


def main():
    args = sys.argv[1:]
    finds, refs, files, show_ns, show_all = [], [], [], False, False
    k = 0
    while k < len(args):
        a = args[k]
        if a == '--find':
            finds.append(args[k + 1]); k += 2; continue
        if a == '--refs':
            refs.append(args[k + 1]); k += 2; continue
        if a == '--ns':
            show_ns = True
        elif a == '--all':
            show_all = True
        else:
            files.append(a)
        k += 1
    ts, ns = load(files)
    if show_ns:
        for p in sorted(ns.o):
            kind, argc = ns.o[p]
            print('%-40s %s%s' % (p, kind, ' %d' % argc if kind == 'Method' else ''))
    out_all = []
    for t in ts:
        out = []
        pr = P(t, ns, 2, out)
        pr.termlist(36, len(t.d), '\\', 0)
        out_all.append((t, out, pr.unknown))
    for t, out, unk in out_all:
        if show_all:
            print('// ---- %s%s' % (t.name, ' (%d parse errors)' % unk if unk else ''))
            print('\n'.join(out))
            continue
        if finds or refs:
            # print the blocks whose header path ends in a wanted name
            n = len(out)
            q = 0
            while q < n:
                line = out[q]
                hit = None
                if '// \\' in line:
                    path = line.rsplit('// ', 1)[1].strip()
                    last = path.rsplit('.', 1)[-1].lstrip('\\')
                    if last in finds or path in finds:
                        hit = path
                if hit:
                    ind = len(line) - len(line.lstrip())
                    block = [line]
                    r = q + 1
                    while r < n:
                        block.append(out[r])
                        if out[r].strip() == '}' and len(out[r]) - len(out[r].lstrip()) == ind:
                            break
                        r += 1
                    print('// %s' % t.name)
                    print('\n'.join(block))
                    q = r + 1
                    continue
                q += 1
            if refs:
                cur = None
                for line in out:
                    if '// \\' in line:
                        cur = line.rsplit('// ', 1)[1].strip()
                    for r in refs:
                        if r in line and '// \\' not in line:
                            print('%s: %s: %s' % (t.name, cur, line.strip()))
        if unk:
            print('// %s: %d parse errors' % (t.name, unk), file=sys.stderr)


if __name__ == '__main__':
    main()
