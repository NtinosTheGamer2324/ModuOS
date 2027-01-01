#!/usr/bin/env python3
"""mdslc - MDSL (ModuOS Shader Language) compiler: MDSL -> WUMCS -> UMCS.

    python3 mdslc.py shader.mdsl -a UMCS  -o shader.umcs
    python3 mdslc.py shader.mdsl -a WUMCS -o shader.wumcs

Targets the UMCS v2.0 execution ABI (sdk/umcs.h, sdk/UMCS_ABI.md).
Lives next to wumcsc.py, which does the final assembly.
"""
import argparse, os, re, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wumcsc

RZ, TEMP_BASE, MAX_INSTRS = 1023, 68, 4096
CMP = {"==": 0, "!=": 1, "<": 2, "<=": 3, ">": 4, ">=": 5}
NEG, ABS = 1, 8

TYPES = {"void": 0, "float": 1, "int": 1, "bool": 1, "float2": 2, "float3": 3,
         "float4": 4, "mat2": 4, "mat3": 9, "mat4": 16}
ALIAS = {"vec2": "float2", "vec3": "float3", "vec4": "float4",
         "float2x2": "mat2", "float3x3": "mat3", "float4x4": "mat4"}


class CompileError(Exception):
    pass


def is_float(t): return t.startswith("float") or t.startswith("mat")
def is_mat(t): return t.startswith("mat")
def vec(n): return "float" if n == 1 else f"float{n}"


# ---------------------------------------------------------------- lexer
TOKEN = re.compile(r"""
 (?P<ws>\s+|//[^\n]*|/\*.*?\*/)
|(?P<num>0[xX][0-9a-fA-F]+|(?:\d+\.\d*|\.\d+)(?:[eE][+-]?\d+)?f?|\d+[eE][+-]?\d+f?|\d+f?)
|(?P<id>[A-Za-z_]\w*)
|(?P<op><<=|>>=|\+\+|--|&&|\|\||<<|>>|[<>=!+\-*/%&|^]=|[-+*/%<>=!~&|^?:;,.(){}\[\]])
""", re.S | re.X)


def lex(src):
    toks, pos, line = [], 0, 1
    while pos < len(src):
        m = TOKEN.match(src, pos)
        if not m:
            raise CompileError(f"line {line}: unexpected character {src[pos]!r}")
        if m.lastgroup != "ws":
            toks.append((m.lastgroup, m.group(), line))
        line += m.group().count("\n")
        pos = m.end()
    toks.append(("eof", "<end of file>", line))
    return toks


# ---------------------------------------------------------------- parser
# Nodes are tuples: (kind, line, ...)
PREC = [["||"], ["&&"], ["|"], ["^"], ["&"], ["==", "!="],
        ["<", "<=", ">", ">="], ["<<", ">>"], ["+", "-"], ["*", "/", "%"]]


class Parser:
    def __init__(self, src):
        self.t, self.i = lex(src), 0
        self.local_size = None

    @property
    def tok(self): return self.t[self.i][1]
    @property
    def line(self): return self.t[self.i][2]

    def err(self, msg): raise CompileError(f"line {self.line}: {msg}")

    def next(self):
        v = self.tok
        self.i += 1
        return v

    def accept(self, s):
        if self.tok == s:
            self.i += 1
            return True
        return False

    def expect(self, s):
        if not self.accept(s):
            self.err(f"expected '{s}' but found '{self.tok}'")

    def ident(self):
        if self.t[self.i][0] != "id":
            self.err(f"expected a name but found '{self.tok}'")
        return self.next()

    def is_type(self): return ALIAS.get(self.tok, self.tok) in TYPES

    def type(self):
        if not self.is_type():
            self.err(f"expected a type but found '{self.tok}'")
        v = self.next()
        return ALIAS.get(v, v)

    def slot(self):
        if not self.accept(":"):
            return None
        if not self.tok.isdigit():
            self.err("expected a slot number after ':'")
        return int(self.next())

    def program(self):
        stage, decls, funcs = None, [], {}
        while self.tok != "<end of file>":
            ln = self.line
            if self.accept("shader"):
                stage = self.ident()
                if stage not in ("vertex", "fragment", "compute"):
                    self.err("shader must be 'vertex', 'fragment' or 'compute'")
                self.expect(";")
                continue
            if self.tok == "local_size":
                self.next()
                self.expect("(")
                dims = []
                while True:
                    if not self.tok.isdigit():
                        self.err("local_size takes numbers, e.g. local_size(64, 1, 1)")
                    dims.append(int(self.next()))
                    if not self.accept(","):
                        break
                if not 1 <= len(dims) <= 3:
                    self.err("local_size takes one to three numbers")
                self.expect(")")
                self.expect(";")
                self.local_size = tuple(dims + [1] * (3 - len(dims)))
                continue
            qual = self.next() if self.tok in ("uniform", "in", "out", "const", "texture",
                                               "buffer", "shared") else None
            if qual in ("buffer", "shared"):
                ty = self.type()
                if ty not in ("float", "int"):
                    self.err(f"'{qual}' elements are 'float' or 'int', not {ty}")
                name = self.ident()
                if qual == "buffer":
                    decls.append(("buffer", ln, ty, name, self.slot()))
                else:
                    self.expect("[")
                    if not self.tok.isdigit() or int(self.tok) < 1:
                        self.err("a shared array needs a constant size, e.g. shared float t[64];")
                    decls.append(("shared", ln, ty, name, int(self.next())))
                    self.expect("]")
                self.expect(";")
                continue
            if qual == "uniform" and self.accept("texture"):
                qual = "texture"
            if qual == "texture":
                name = self.ident()
                decls.append(("texture", ln, "texture", name, self.slot()))
                self.expect(";")
                continue
            ty = self.type()
            name = self.ident()
            if self.tok == "(" and qual is None:
                self.next()
                params = []
                while not self.accept(")"):
                    params.append((self.type(), self.ident()))
                    if self.tok != ")":
                        self.expect(",")
                if name in funcs:
                    self.err(f"function '{name}' is defined twice")
                funcs[name] = (ty, params, self.block(), ln)
                continue
            if qual in ("uniform", "in", "out"):
                decls.append((qual, ln, ty, name, self.slot()))
            else:
                init = self.expr() if self.accept("=") else None
                decls.append((qual or "global", ln, ty, name, init))
            self.expect(";")
        if not stage:
            raise CompileError("missing 'shader vertex;', 'shader fragment;' or 'shader compute;' at the top")
        return stage, decls, funcs

    def block(self):
        ln = self.line
        self.expect("{")
        body = []
        while not self.accept("}"):
            if self.tok == "<end of file>":
                self.err("missing '}'")
            body.append(self.statement())
        return ("block", ln, body)

    def statement(self):
        ln = self.line
        if self.tok == "{":
            return self.block()
        if self.accept("if"):
            self.expect("("); c = self.expr(); self.expect(")")
            then = self.statement()
            other = self.statement() if self.accept("else") else None
            return ("if", ln, c, then, other)
        if self.accept("while"):
            self.expect("("); c = self.expr(); self.expect(")")
            return ("loop", ln, None, c, None, self.statement())
        if self.accept("for"):
            self.expect("(")
            init = None if self.tok == ";" else self.simple()
            self.expect(";")
            c = None if self.tok == ";" else self.expr()
            self.expect(";")
            step = None if self.tok == ")" else self.simple()
            self.expect(")")
            return ("loop", ln, init, c, step, self.statement())
        if self.accept("return"):
            v = None if self.tok == ";" else self.expr()
            self.expect(";")
            return ("return", ln, v)
        for kw in ("break", "continue", "discard"):
            if self.accept(kw):
                self.expect(";")
                return (kw, ln)
        s = self.simple()
        self.expect(";")
        return s

    def simple(self):
        ln = self.line
        const = self.accept("const")
        if self.is_type() and self.t[self.i + 1][0] == "id":
            ty, decls = self.type(), []
            while True:
                name = self.ident()
                decls.append((name, self.expr() if self.accept("=") else None))
                if not self.accept(","):
                    return ("decl", ln, ty, decls, const)
        if self.tok in ("++", "--"):
            op = self.next()
            return ("assign", ln, self.unary(), op[0] + "=", ("num", ln, "int", 1))
        e = self.expr()
        if self.tok in ("++", "--"):
            return ("assign", ln, e, self.next()[0] + "=", ("num", ln, "int", 1))
        if self.tok in ("=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="):
            op = self.next()
            return ("assign", ln, e, op, self.expr())
        return ("exprstmt", ln, e)

    def expr(self):
        c = self.binary(0)
        ln = self.line
        if self.accept("?"):
            a = self.expr()
            self.expect(":")
            return ("ternary", ln, c, a, self.expr())
        return c

    def binary(self, level):
        if level == len(PREC):
            return self.unary()
        a = self.binary(level + 1)
        while self.tok in PREC[level]:
            ln, op = self.line, self.next()
            a = ("bin", ln, op, a, self.binary(level + 1))
        return a

    def unary(self):
        ln = self.line
        if self.tok in ("-", "!", "~", "+"):
            op = self.next()
            a = self.unary()
            return a if op == "+" else ("un", ln, op, a)
        return self.postfix()

    def postfix(self):
        ln = self.line
        kind, v, _ = self.t[self.i]
        if kind == "num":
            self.next()
            if v.lower().startswith("0x"):
                e = ("num", ln, "int", int(v, 16))
            elif any(ch in v for ch in ".eEf"):
                e = ("num", ln, "float", float(v.rstrip("f")))
            else:
                e = ("num", ln, "int", int(v))
        elif v in ("true", "false"):
            self.next()
            e = ("num", ln, "bool", int(v == "true"))
        elif self.accept("("):
            e = self.expr()
            self.expect(")")
        else:
            name = self.ident()
            if self.accept("("):
                args = []
                while not self.accept(")"):
                    args.append(self.expr())
                    if self.tok != ")":
                        self.expect(",")
                e = ("call", ln, ALIAS.get(name, name), args)
            else:
                e = ("var", ln, name)
        while True:
            if self.accept("."):
                e = ("swizzle", ln, e, self.ident())
            elif self.accept("["):
                idx = self.expr()
                self.expect("]")
                e = ("index", ln, e, idx)
            else:
                return e


# ---------------------------------------------------------------- code generator
class Val:
    def __init__(self, type, regs, writable=False):
        self.type, self.regs, self.writable = type, list(regs), writable


class Compiler:
    def __init__(self, source):
        parser = Parser(source)
        self.stage, self.decls, self.funcs = parser.program()
        self.local_size = parser.local_size
        self.shared_bytes = 0
        self.code, self.notes = [], []
        self.next = TEMP_BASE
        self.nlabel, self.line = 0, 0
        self.scopes = [{}]
        self.loops, self.calls = [], []   # (break, continue), (name, type, result, end)

    def err(self, msg): raise CompileError(f"line {self.line}: {msg}")

    # -- emit helpers
    def emit(self, text): self.code.append("    " + text)
    def label(self):
        self.nlabel += 1
        return f"L{self.nlabel}"
    def place(self, l): self.code.append(f"{l}:")

    def alloc(self, n):
        if self.next + n > RZ:
            self.err("shader needs too many registers")
        r = list(range(self.next, self.next + n))
        self.next += n
        return r

    def op(self, name, rd, rs=RZ, rt=RZ, ra=RZ, mod=0, pred=0):
        s = f"{name:8}r{rd}, r{rs}, r{rt}, r{ra}"
        if mod: s += f", mod={mod}"
        if pred: s += f", pred={pred}"
        self.emit(s)

    def op1(self, name, a, mod=0):
        out = self.alloc(len(a.regs))
        for d, s in zip(out, a.regs):
            self.op(name, d, s, mod=mod)
        return Val(a.type, out)

    def op2(self, name, a, b, type=None):
        n = max(len(a.regs), len(b.regs))
        out = self.alloc(n)
        for i, d in enumerate(out):
            self.op(name, d, a.regs[i % len(a.regs)], b.regs[i % len(b.regs)])
        return Val(type or a.type, out)

    def movi(self, rd, value, pred=0):
        self.emit(f"MOVI    r{rd}, {value}" + (f", pred={pred}" if pred else ""))

    def const(self, type, value):
        r = self.alloc(1)
        if type == "float":
            try:
                struct.pack("<f", value)
            except OverflowError:
                self.err("float constant out of range")
            self.movi(r[0], repr(float(value)))
        else:
            if not -2**31 <= value < 2**32:
                self.err("integer constant does not fit in 32 bits")
            self.movi(r[0], int(value))
        return Val(type, r)

    def move(self, dst, src):
        for d, s in zip(dst, src):
            if d != s:
                self.op("MOV", d, s)

    def copy(self, v):
        out = self.alloc(len(v.regs))
        self.move(out, v.regs)
        return Val(v.type, out)

    # -- types
    def convert(self, v, type):
        if v.type == type:
            return v
        if v.type == "void":
            self.err("this function returns nothing")
        if type == "float" and v.type in ("int", "bool"):
            return Val("float", self.op1("I2F", v).regs)
        if type == "int" and v.type == "bool":
            return Val("int", v.regs)
        if type.startswith("float") and len(v.regs) == 1:     # splat a scalar
            return Val(type, self.convert(v, "float").regs * TYPES[type])
        self.err(f"cannot turn {v.type} into {type} (write an explicit constructor)")

    def scalar(self, node, type):
        v = self.eval(node)
        if len(v.regs) != 1 or v.type == "void":
            self.err(f"expected a single {type}, got {v.type}")
        return self.convert(v, type)

    # -- names
    def lookup(self, name):
        for s in reversed(self.scopes):
            if name in s:
                return s[name]
        self.err(f"unknown name '{name}'")

    def declare(self, name, val):
        if name in self.scopes[-1]:
            self.err(f"'{name}' is already declared")
        self.scopes[-1][name] = val
        return val

    # -- expressions
    def has_call(self, node):
        if isinstance(node, tuple):
            if node[0] == "call" and node[2] in self.funcs:
                return True
            return any(self.has_call(x) for x in node)
        return isinstance(node, list) and any(self.has_call(x) for x in node)

    def eval_list(self, nodes):
        """Evaluate left to right, protecting earlier values from later calls."""
        vals = []
        for i, n in enumerate(nodes):
            v = self.eval(n)
            if self.has_call(list(nodes[i + 1:])):
                v = self.copy(v)
            vals.append(v)
        return vals

    def eval(self, n):
        kind, self.line = n[0], n[1]
        if kind == "num":
            return self.const(n[2], n[3])
        if kind == "var":
            v = self.lookup(n[2])
            if v.type == "texture":
                self.err("a texture can only be used in texture() or fetch()")
            if v.type in ("buffer", "shared"):
                self.err(f"'{n[2]}' is memory: index it, e.g. {n[2]}[i]")
            return v
        if kind == "swizzle":
            v, s = self.eval(n[2]), n[3]
            if not (v.type.startswith("float")):
                self.err(f"cannot swizzle a {v.type}")
            for chars in ("xyzw", "rgba"):
                if len(s) <= 4 and all(c in chars for c in s):
                    ix = [chars.index(c) for c in s]
                    if max(ix) >= len(v.regs):
                        break
                    return Val(vec(len(ix)), [v.regs[i] for i in ix],
                               v.writable and len(set(ix)) == len(ix))
            self.err(f"bad swizzle '.{s}' on {v.type}")
        if kind == "index":
            if self.is_mem(n[2]):
                bv = self.lookup(n[2][2])
                out = self.alloc(1)
                self.mem_op(True, bv, self.mem_addr(n[3]), out[0])
                return Val(bv.elem, out)
            v = self.eval(n[2])
            if n[3][0] != "num" or n[3][2] != "int":
                self.err("only constant integer indexes are supported")
            i = n[3][3]
            size = int(v.type[3]) if is_mat(v.type) else len(v.regs)
            if not v.type.startswith(("float", "mat")) or size < 2 or not 0 <= i < size:
                self.err(f"bad index on {v.type}")
            if is_mat(v.type):
                return Val(vec(size), v.regs[i * size:(i + 1) * size], v.writable)
            return Val("float", [v.regs[i]], v.writable)
        if kind == "un":
            a = self.eval(n[3])
            if n[2] == "-":
                if is_float(a.type):
                    return self.op1("MOV", a, mod=NEG)
                return self.op2("ISUB", Val("int", [RZ]), self.convert(a, "int"), "int")
            if n[2] == "~":
                return self.op1("NOT", self.convert(a, "int"))
            if len(a.regs) != 1:
                self.err("'!' needs a single value")
            return self.compare("==", a, Val(a.type, [RZ]))
        if kind == "bin":
            op = n[2]
            if op in ("&&", "||"):
                out, end = self.alloc(1), self.label()
                self.move(out, self.truth(n[3]).regs)
                self.op("ICMP", 1, out[0], mod=CMP["!="])
                self.emit(f"{'BRAPN' if op == '&&' else 'BRAP':8}{end}, pred=1")
                self.move(out, self.truth(n[4]).regs)
                self.place(end)
                return Val("bool", out)
            a, b = self.eval_list([n[3], n[4]])
            return self.arith(op, a, b)
        if kind == "ternary":
            other, end = self.label(), self.label()
            self.branch_unless(n[2], other)
            out = self.alloc(16)
            a = self.eval(n[3]); self.move(out, a.regs); pa = len(self.code)
            self.emit(f"BRA     {end}")
            self.place(other)
            b = self.eval(n[4]); self.move(out, b.regs)
            type = a.type
            if a.type != b.type:
                if {a.type, b.type} != {"int", "float"}:
                    self.err(f"'?:' branches differ: {a.type} and {b.type}")
                conv = f"    I2F     r{out[0]}, r{out[0]}, r{RZ}, r{RZ}"
                if b.type == "int":
                    self.code.append(conv)
                else:
                    self.code.insert(pa, conv)
                type = "float"
            self.place(end)
            return Val(type, out[:len(a.regs)])
        if kind == "call":
            return self.call(n[2], n[3])

    def truth(self, node):
        v = self.eval(node)
        if len(v.regs) != 1 or v.type == "void":
            self.err("a condition must be a single value")
        if v.type == "bool":
            return v
        return self.compare("!=", v, Val(v.type, [RZ]))

    def set_pred(self, op, a, b):
        if len(a.regs) != 1 or len(b.regs) != 1:
            self.err(f"'{op}' works on single values only (compare components)")
        if "float" in (a.type, b.type):
            a, b, name = self.convert(a, "float"), self.convert(b, "float"), "FCMP"
        else:
            name = "ICMP"
        self.op(name, 1, a.regs[0], b.regs[0], mod=CMP[op])

    def compare(self, op, a, b):
        out = self.alloc(1)
        self.set_pred(op, a, b)
        self.movi(out[0], 0)
        self.movi(out[0], 1, pred=1)
        return Val("bool", out)

    def branch_unless(self, node, target):
        if node[0] == "bin" and node[2] in CMP:
            self.line = node[1]
            self.set_pred(node[2], *self.eval_list([node[3], node[4]]))
        else:
            self.op("ICMP", 1, self.truth(node).regs[0], mod=CMP["!="])
        self.emit(f"BRAPN   {target}, pred=1")

    def arith(self, op, a, b):
        if "void" in (a.type, b.type):
            self.err("this function returns nothing")
        if op in CMP:
            return self.compare(op, a, b)
        if op in ("&", "|", "^", "<<", ">>"):
            name = {"&": "AND", "|": "OR", "^": "XOR", "<<": "SHL", ">>": "SAR"}[op]
            return self.op2(name, self.convert(a, "int"), self.convert(b, "int"), "int")
        if op == "*" and (is_mat(a.type) and len(b.regs) > 1 or
                          is_mat(b.type) and len(a.regs) > 1):
            return self.matmul(a, b)
        if not is_float(a.type) and not is_float(b.type):
            name = {"+": "IADD", "-": "ISUB", "*": "IMUL", "/": "IDIV", "%": "IMOD"}[op]
            return self.op2(name, self.convert(a, "int"), self.convert(b, "int"), "int")
        if len(a.regs) == 1:
            a = self.convert(a, "float")
        if len(b.regs) == 1:
            b = self.convert(b, "float")
        if len(a.regs) > 1 and len(b.regs) > 1 and a.type != b.type:
            self.err(f"size mismatch: {a.type} {op} {b.type}")
        type = a.type if len(a.regs) >= len(b.regs) else b.type
        if op == "%":
            q = self.floor(self.op2("FDIV", a, b, type))
            return self.op2("FSUB", a, self.op2("FMUL", q, b, type), type)
        return self.op2({"+": "FADD", "-": "FSUB", "*": "FMUL", "/": "FDIV"}[op], a, b, type)

    def matmul(self, a, b):
        n = int((a if is_mat(a.type) else b).type[3])
        for v in (a, b):
            if v.type not in (f"mat{n}", f"float{n}"):
                self.err(f"cannot multiply {a.type} by {b.type}")
        A = lambda r, c: a.regs[c * n + r] if is_mat(a.type) else a.regs[c]
        B = lambda r, c: b.regs[c * n + r] if is_mat(b.type) else b.regs[r]
        rows = n if is_mat(a.type) else 1
        cols = n if is_mat(b.type) else 1
        out = self.alloc(rows * cols)
        for c in range(cols):
            for r in range(rows):
                d = out[c * rows + r]
                self.op("FMUL", d, A(r, 0), B(0, c))
                for k in range(1, n):
                    self.op("FFMA", d, A(r, k), B(k, c), d)
        return Val(a.type if rows * cols == n * n else f"float{n}", out)

    def floor(self, x):
        t = self.op1("I2F", self.op1("F2I", x))
        for r, s in zip(t.regs, x.regs):
            one, big = self.const("float", 1.0).regs[0], self.const("float", 8388608.0).regs[0]
            self.op("FCMP", 1, r, s, mod=CMP[">"])
            self.op("FSUB", r, r, one, pred=1)
            self.op("FCMP", 1, s, big, mod=CMP[">="] | ABS)   # already whole
            self.op("MOV", r, s, pred=1)
        return Val(x.type, t.regs)

    def dot(self, a, b):
        out = self.alloc(1)
        self.op("FMUL", out[0], a.regs[0], b.regs[0])
        for x, y in zip(a.regs[1:], b.regs[1:]):
            self.op("FFMA", out[0], x, y, out[0])
        return Val("float", out)

    # -- calls
    UNARY = {"sin": "FSIN", "cos": "FCOS", "sqrt": "FSQRT", "rsqrt": "FRSQ",
             "log2": "FLOG2", "exp2": "FEXP2", "saturate": "FSAT"}
    ARITY = {"abs": 1, "floor": 1, "fract": 1, "length": 1, "normalize": 1, "exp": 1,
             "log": 1, "min": 2, "max": 2, "pow": 2, "mod": 2, "step": 2, "dot": 2,
             "cross": 2, "reflect": 2, "distance": 2, "clamp": 3, "mix": 3, "lerp": 3,
             "smoothstep": 3, **{k: 1 for k in UNARY}}

    ATOMICS = {"atomic_add": 0, "atomic_min": 1, "atomic_max": 2, "atomic_umin": 3,
               "atomic_umax": 4, "atomic_and": 5, "atomic_or": 6, "atomic_xor": 7}

    # -- compute memory
    def is_mem(self, node):
        if node[0] != "var":
            return False
        for s in reversed(self.scopes):
            if node[2] in s:
                return s[node[2]].type in ("buffer", "shared")
        return False

    def mem_addr(self, idx_node):
        """Byte offset (index * 4) in a fresh register."""
        idx = self.scalar(idx_node, "int")
        return self.op2("SHL", idx, self.const("int", 2), "int")

    def mem_op(self, load, bv, addr, reg):
        if bv.type == "buffer":
            name, tex = ("LDG" if load else "STG"), bv.slot
        else:
            name, tex = ("LDS" if load else "STS"), 0
        self.emit(f"{name:8}r{reg}, [r{addr.regs[0]} + {bv.base}], tex={tex}, sz=2")

    def mem_assign(self, target, op, value):
        bv = self.lookup(target[2][2])
        addr = self.mem_addr(target[3])
        if op != "=":
            cur = self.alloc(1)
            self.mem_op(True, bv, addr, cur[0])
            rhs = self.eval(value)
            v = self.arith(op[:-1], Val(bv.elem, cur), rhs)
        else:
            v = self.eval(value)
        v = self.convert(v, bv.elem)
        if len(v.regs) != 1:
            self.err("a buffer element holds a single number")
        self.mem_op(False, bv, addr, v.regs[0])

    def atomic(self, name, nodes):
        if self.stage != "compute":
            self.err(f"{name}() only works in compute shaders")
        if len(nodes) != 2:
            self.err(f"{name}(buffer[i], value) takes two arguments")
        t = nodes[0]
        if t[0] != "index" or not self.is_mem(t[2]):
            self.err(f"the first argument of {name}() must be an element, e.g. counts[i]")
        bv = self.lookup(t[2][2])
        if bv.elem != "int":
            self.err(f"{name}() works on 'int' memory")
        addr = self.mem_addr(t[3])
        val = self.copy(self.scalar(nodes[1], "int"))
        tex = bv.slot if bv.type == "buffer" else 255
        self.emit(f"{'ATOMIC':8}r{val.regs[0]}, [r{addr.regs[0]} + {bv.base}], "
                  f"tex={tex}, sz={self.ATOMICS[name]}")
        return Val("int", val.regs)

    def call(self, name, nodes):
        if name in ("barrier", "memory_barrier"):
            if self.stage != "compute":
                self.err(f"{name}() only works in compute shaders")
            if nodes:
                self.err(f"{name}() takes no arguments")
            self.emit("BAR" if name == "barrier" else f"{'MEMBAR':8}r0, [r0 + 0], tex=0, sz=0")
            return Val("void", [])
        if name in self.ATOMICS:
            return self.atomic(name, nodes)
        if name in self.funcs:
            return self.inline(name, nodes)
        if name in TYPES and name != "void":
            return self.construct(name, self.eval_list(nodes))
        if name in ("texture", "sample", "fetch"):
            return self.sample(name, nodes)
        if name not in self.ARITY:
            self.err(f"unknown function '{name}'")
        if len(nodes) != self.ARITY[name]:
            self.err(f"{name}() takes {self.ARITY[name]} argument(s)")
        a = self.eval_list(nodes)
        if any(v.type == "void" or is_mat(v.type) for v in a):
            self.err(f"{name}() needs floats or vectors")
        if name in ("abs", "min", "max", "clamp") and all(v.type in ("int", "bool") for v in a):
            return self.int_builtin(name, a)
        size = max(len(v.regs) for v in a)
        a = [self.convert(v, "float") if len(v.regs) == 1 else v for v in a]
        if any(len(v.regs) not in (1, size) for v in a):
            self.err(f"{name}() arguments have different sizes")
        t = vec(size)
        f = lambda op, x, y: self.op2(op, x, y, t)
        add, sub = lambda x, y: f("FADD", x, y), lambda x, y: f("FSUB", x, y)
        mul, div = lambda x, y: f("FMUL", x, y), lambda x, y: f("FDIV", x, y)
        k = lambda v: self.const("float", v)
        if name in self.UNARY:
            return self.op1(self.UNARY[name], a[0])
        if name == "abs": return self.op1("MOV", a[0], mod=ABS)
        if name == "min": return f("FMIN", *a)
        if name == "max": return f("FMAX", *a)
        if name == "clamp": return f("FMIN", f("FMAX", a[0], a[1]), a[2])
        if name in ("mix", "lerp"): return add(a[0], mul(sub(a[1], a[0]), a[2]))
        if name == "floor": return self.floor(a[0])
        if name == "fract": return sub(a[0], self.floor(a[0]))
        if name == "mod": return sub(a[0], mul(a[1], self.floor(div(a[0], a[1]))))
        if name == "pow": return self.op1("FEXP2", mul(a[1], self.op1("FLOG2", a[0])))
        if name == "exp": return self.op1("FEXP2", mul(a[0], k(1.4426950408889634)))
        if name == "log": return mul(self.op1("FLOG2", a[0]), k(0.6931471805599453))
        if name == "step":
            out = self.alloc(size)
            for i, d in enumerate(out):
                self.movi(d, "0.0")
                self.op("FCMP", 1, a[1].regs[i % len(a[1].regs)],
                        a[0].regs[i % len(a[0].regs)], mod=CMP[">="])
                self.movi(d, "1.0", pred=1)
            return Val(t, out)
        if name == "smoothstep":
            x = self.op1("FSAT", div(sub(a[2], a[0]), sub(a[1], a[0])))
            return mul(mul(x, x), sub(k(3.0), mul(k(2.0), x)))
        if len({len(v.regs) for v in a}) != 1:
            self.err(f"{name}() needs vectors of the same size")
        if name == "dot": return self.dot(*a)
        if name in ("length", "distance"):
            d = a[0] if name == "length" else sub(*a)
            return self.op1("FSQRT", self.dot(d, d))
        if name == "normalize":
            return mul(a[0], self.op1("FRSQ", self.dot(a[0], a[0])))
        if name == "reflect":
            i, nm = a
            return sub(i, mul(nm, mul(k(2.0), self.dot(nm, i))))
        if size != 3:
            self.err("cross() needs two float3 values")
        x, y = a
        pick = lambda v, ix: Val(t, [v.regs[j] for j in ix])
        return sub(mul(pick(x, (1, 2, 0)), pick(y, (2, 0, 1))),
                   mul(pick(x, (2, 0, 1)), pick(y, (1, 2, 0))))

    def int_builtin(self, name, a):
        def choose(x, y, op):
            out = self.copy(Val("int", x.regs))
            self.set_pred(op, Val("int", y.regs), Val("int", out.regs))
            self.op("MOV", out.regs[0], y.regs[0], pred=1)
            return out
        if name == "abs":
            return choose(a[0], self.op2("ISUB", Val("int", [RZ]), a[0], "int"), ">")
        if name == "min": return choose(a[0], a[1], "<")
        if name == "max": return choose(a[0], a[1], ">")
        return choose(choose(a[0], a[1], ">"), a[2], "<")

    def construct(self, type, args):
        n = TYPES[type]
        if any(v.type == "void" for v in args) or not args:
            self.err(f"{type}() needs values")
        if type in ("float", "int", "bool"):
            if len(args) != 1:
                self.err(f"{type}() takes one value")
            v = args[0]
            if len(v.regs) > 1:
                v = Val("float", v.regs[:1])
            if type == "bool":
                return self.compare("!=", v, Val(v.type, [RZ]))
            if type == "int" and v.type == "float":
                return Val("int", self.op1("F2I", v).regs)
            return self.convert(v, type)
        regs = []
        for v in args:
            regs += self.convert(v, "float").regs if len(v.regs) == 1 else v.regs
        if len(args) == 1 and len(regs) == 1:
            if is_mat(type):
                side = int(type[3])
                regs = [regs[0] if i % (side + 1) == 0 else RZ for i in range(n)]
            else:
                regs = regs * n
        elif len(args) == 1 and is_mat(type) and is_mat(args[0].type):
            old, new = int(args[0].type[3]), int(type[3])
            if new > old:
                self.err("cannot grow a matrix")
            regs = [args[0].regs[c * old + r] for c in range(new) for r in range(new)]
        elif len(args) == 1 and len(regs) > n:
            regs = regs[:n]                      # float3(v4) keeps xyz
        if len(regs) != n:
            self.err(f"{type}() needs {n} numbers, got {len(regs)}")
        return Val(type, regs)

    def sample(self, name, nodes):
        if len(nodes) != 2:
            self.err(f"use {name}(myTexture, coords)")
        if nodes[0][0] != "var" or self.lookup(nodes[0][2]).type != "texture":
            self.err(f"the first argument of {name}() must be a texture")
        slot = self.lookup(nodes[0][2]).slot
        c = self.eval(nodes[1])
        if c.type != "float2":
            self.err(f"{name}() coords must be a float2")
        uv = self.copy(c)
        if name == "fetch":
            uv = self.op1("F2I", uv)
        out = self.alloc(4)
        op = "TEXF" if name == "fetch" else "TEX"
        self.emit(f"{op:8}r{out[0]}, [r{uv.regs[0]} + 0], tex={slot}, sz=2")
        return Val("float4", out)

    def inline(self, name, nodes):
        ret, params, body, _ = self.funcs[name]
        if any(c[0] == name for c in self.calls):
            self.err(f"recursion is not supported ('{name}')")
        if len(nodes) != len(params):
            self.err(f"{name}() takes {len(params)} argument(s)")
        args = self.eval_list(nodes)
        scope = {}
        for (ty, pname), v in zip(params, args):
            v = self.convert(v, ty)
            p = self.copy(v)
            scope[pname] = Val(ty, p.regs, True)
        result = self.alloc(TYPES[ret])
        for r in result:
            self.op("MOV", r)
        end = self.label()
        saved = self.scopes, self.loops, self.line
        self.scopes, self.loops = [self.scopes[0], scope], []
        self.calls.append((name, ret, result, end))
        self.statement(body)
        self.calls.pop()
        self.scopes, self.loops, self.line = saved
        self.place(end)
        return Val(ret, result)

    # -- statements
    def statement(self, n):
        kind, self.line = n[0], n[1]
        mark = self.next
        if kind == "decl":
            _, _, ty, decls, const = n
            if ty == "void":
                self.err("a variable cannot be void")
            for name, init in decls:
                regs = self.alloc(TYPES[ty])
                mark = self.next
                if init is None:
                    for r in regs:
                        self.op("MOV", r)
                else:
                    self.move(regs, self.convert(self.eval(init), ty).regs)
                self.declare(name, Val(ty, regs, not const))
                self.next = mark
            return
        if kind == "block":
            self.scopes.append({})
            top = self.next
            for s in n[2]:
                self.statement(s)
            self.scopes.pop()
            self.next = top
            return
        if kind == "assign":
            _, _, target, op, value = n
            if target[0] == "index" and self.is_mem(target[2]):
                self.mem_assign(target, op, value)
                self.next = mark
                return
            dst = self.eval(target)
            if not dst.writable:
                self.err("cannot assign to this (input, uniform, const or repeated swizzle)")
            start = len(self.code)
            v = self.eval(value)
            if op != "=":
                v = self.arith(op[:-1], Val(dst.type, dst.regs), v)
            v = self.convert(v, dst.type)
            if set(v.regs) & set(dst.regs):
                v = self.copy(v)
            elif self.retarget(start, mark, v.regs, dst.regs):
                v = Val(v.type, dst.regs)
            self.move(dst.regs, v.regs)
        elif kind == "exprstmt":
            self.eval(n[2])
        elif kind == "if":
            _, _, cond, then, other = n
            skip, end = self.label(), self.label()
            self.branch_unless(cond, skip)
            self.scoped(then)
            if other:
                self.emit(f"BRA     {end}")
            self.place(skip)
            if other:
                self.scoped(other)
                self.place(end)
        elif kind == "loop":
            _, _, init, cond, step, body = n
            self.scopes.append({})
            if init:
                self.statement(init)
            top, cont, end = self.label(), self.label(), self.label()
            self.place(top)
            if cond:
                m = self.next
                self.branch_unless(cond, end)
                self.next = m
            self.loops.append((end, cont))
            self.scoped(body)
            self.loops.pop()
            self.place(cont)
            if step:
                self.statement(step)
            self.emit(f"BRA     {top}")
            self.place(end)
            self.scopes.pop()
        elif kind in ("break", "continue"):
            if not self.loops:
                self.err(f"'{kind}' outside a loop")
            self.emit(f"BRA     {self.loops[-1][kind == 'continue']}")
        elif kind == "discard":
            if self.stage != "fragment":
                self.err("'discard' only works in fragment shaders")
            here = self.label()
            self.place(here)
            self.emit(f"KILL    {here}")
        elif kind == "return":
            _, ret, result, end = self.calls[-1]
            if ret == "void":
                if n[2]:
                    self.err("a void function cannot return a value")
            else:
                if not n[2]:
                    self.err(f"return needs a {ret}")
                self.move(result, self.convert(self.eval(n[2]), ret).regs)
            self.emit(f"BRA     {end}")
        self.next = mark

    def retarget(self, start, mark, temps, dst):
        """Rename this statement's result temporaries to the destination registers."""
        code = self.code[start:]
        if len(set(temps)) != len(temps) or any(t < mark or t == RZ for t in temps):
            return False
        # TEX needs consecutive registers; labels and branches are left alone
        if any(l.endswith(":") or l.split()[0].startswith(("TEX", "BR", "KILL")) for l in code):
            return False
        used = {int(r) for l in code for r in re.findall(r"\br(\d+)\b", l)}
        if used & set(dst):
            return False
        names = dict(zip(temps, dst))
        sub = lambda m: f"r{names.get(int(m[1]), int(m[1]))}"
        self.code[start:] = [re.sub(r"\br(\d+)\b", sub, l) for l in code]
        return True

    def scoped(self, stmt):
        self.scopes.append({})
        top = self.next
        self.statement(stmt)
        self.scopes.pop()
        self.next = top

    # -- program
    CS_BUILTINS = {
        "local_x": 0, "local_y": 1, "local_z": 2, "local_index": 3,
        "group_x": 4, "group_y": 5, "group_z": 6,
        "global_x": 8, "global_y": 9, "global_z": 10,
        "num_groups_x": 12, "num_groups_y": 13, "num_groups_z": 14,
        "local_size_x": 16, "local_size_y": 17, "local_size_z": 18,
    }

    def globals(self):
        vs = self.stage == "vertex"
        cs = self.stage == "compute"
        g = self.scopes[0]
        if cs:
            if not self.local_size:
                raise CompileError("a compute shader needs local_size(x, y, z); "
                                   "e.g. local_size(64, 1, 1);")
            x, y, z = self.local_size
            if not (1 <= x <= 128 and 1 <= y <= 128 and 1 <= z <= 64 and x * y * z <= 128):
                raise CompileError(f"local_size({x}, {y}, {z}) is too big: at most 128 "
                                   "invocations per group (x, y <= 128, z <= 64)")
            for name, reg in self.CS_BUILTINS.items():
                g[name] = Val("int", [reg])
            self.notes.append(f"local_size({x}, {y}, {z})")
        elif self.local_size:
            raise CompileError("local_size only belongs in compute shaders")
        elif vs:
            g["position"] = Val("float4", range(32, 36), True)
        else:
            g["color"] = Val("float4", range(64, 68), True)
            g["fragcoord"] = Val("float4", range(32, 36))
        used = {"in": set(), "out": set(), "texture": set(), "buffer": set()}
        offset = 0
        for qual, self.line, ty, name, extra in self.decls:
            if cs and qual in ("in", "out", "texture"):
                self.err(f"compute shaders have no '{qual}' (use buffer / uniform)")
            if qual in ("buffer", "shared") and not cs:
                self.err(f"'{qual}' only works in compute shaders")
            if qual == "buffer":
                slot = extra if extra is not None else next(
                    i for i in range(99) if i not in used["buffer"])
                if slot >= 4 or slot in used["buffer"]:
                    self.err(f"buffer slot {slot} is taken or above 3")
                used["buffer"].add(slot)
                v = Val("buffer", [])
                v.slot, v.elem, v.base = slot, ty, 0
                self.notes.append(f"buffer {ty} {name}: storage slot {slot}")
                self.declare(name, v)
                continue
            if qual == "shared":
                v = Val("shared", [])
                v.elem, v.base = ty, self.shared_bytes
                self.shared_bytes += 4 * extra
                if self.shared_bytes > 16384:
                    self.err("shared memory is limited to 16384 bytes")
                self.notes.append(f"shared {ty} {name}[{extra}]: shared byte {v.base}")
                self.declare(name, v)
                continue
            if qual in ("in", "out", "texture"):
                if qual == "out" and not vs:
                    self.err("fragment shaders write the built-in 'color'; no 'out' needed")
                limit = 8
                slot = extra if extra is not None else next(
                    i for i in range(99) if i not in used[qual])
                if slot >= limit or slot in used[qual]:
                    self.err(f"{qual} slot {slot} is taken or above {limit - 1}")
                used[qual].add(slot)
                if qual == "texture":
                    v = Val("texture", [])
                    v.slot = slot
                    self.notes.append(f"texture {name}: slot {slot}")
                else:
                    if ty not in ("float", "float2", "float3", "float4", "int"):
                        self.err(f"'{qual}' cannot be {ty}")
                    base = slot * 4 + (36 if qual == "out" else 0)
                    v = Val(ty, range(base, base + TYPES[ty]), qual == "out")
                    what = "attribute" if vs and qual == "in" else "varying"
                    self.notes.append(f"{qual} {ty} {name}: {what} {slot} = r{base}")
            elif qual == "uniform":
                if ty == "void":
                    self.err("a uniform cannot be void")
                regs = self.alloc(TYPES[ty])
                self.notes.append(f"uniform {ty} {name}: constant buffer 0, byte {offset}")
                for r in regs:
                    self.emit(f"LDU     r{r}, [r{RZ} + {offset}], tex=0, sz=2")
                    offset += 4
                v = Val(ty, regs)
            else:
                if ty == "void":
                    self.err("a variable cannot be void")
                regs = self.alloc(TYPES[ty])
                mark = self.next
                if extra is not None:
                    self.move(regs, self.convert(self.eval(extra), ty).regs)
                elif qual == "const":
                    self.err("a const needs a value")
                self.next = mark
                v = Val(ty, regs, qual != "const")
            self.declare(name, v)

    def compile(self):
        self.globals()
        if "main" not in self.funcs or self.funcs["main"][:2] != ("void", []):
            raise CompileError("need a 'void main()' function")
        end = self.label()
        self.calls.append(("main", "void", [], end))
        self.scopes.append({})
        self.statement(self.funcs["main"][2])
        self.place(end)
        self.emit("EXIT")
        count = sum(1 for l in self.code if not l.endswith(":"))
        if count > MAX_INSTRS:
            raise CompileError(f"shader is {count} instructions; the UMCS limit is {MAX_INSTRS}")
        head = [f"; generated by mdslc - {self.stage} shader"] + [f"; {x}" for x in self.notes]
        if self.stage == "compute":
            x, y, z = self.local_size
            head.append(f".compute {x} {y} {z} {self.shared_bytes}")
        return "\n".join(head + [""] + self.code) + "\n"


def compile_to_wumcs(source):
    try:
        return Compiler(source).compile()
    except RecursionError:
        raise CompileError("expression or nesting is too deep")


def assemble(wumcs):
    asm = wumcsc.Assembler()
    return asm.to_binary(asm.assemble(wumcs.splitlines()))


def main():
    ap = argparse.ArgumentParser(prog="mdslc", description="ModuOS Shader Language compiler")
    ap.add_argument("input", help="input .mdsl file")
    ap.add_argument("-a", required=True, type=str.upper, choices=["UMCS", "WUMCS"],
                    help="what to generate")
    ap.add_argument("-o", required=True, metavar="OUTFILE", help="output file")
    args = ap.parse_args()
    try:
        with open(args.input, encoding="utf-8-sig") as f:
            text = compile_to_wumcs(f.read())
        data = text.encode() if args.a == "WUMCS" else assemble(text)
        with open(args.o, "wb") as f:
            f.write(data)
    except (CompileError, wumcsc.AsmError, OSError, UnicodeError) as e:
        sys.exit(f"mdslc: {args.input}: error: {e}")
    print(f"mdslc: wrote {args.o} ({len(data)} bytes)")


if __name__ == "__main__":
    main()