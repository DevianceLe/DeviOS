#!/usr/bin/env python3
"""gen-dv.py -- DeviOS: CPython 3.15.3's file lists in dvmake terms.

  python3 -I ports/python/gen-dv.py CONFIGURED-PYTHON-DIR > ports/python/python-lists.dv
  python3 -I ports/python/gen-dv.py CONFIGURED-PYTHON-DIR --config > ports/python/config.c
  python3 -I ports/python/gen-dv.py CONFIGURED-PYTHON-DIR --sysconfig ports/python/pyconfig.h \
      > ports/python/_sysconfigdata.py

CONFIGURED-PYTHON-DIR is an unpacked Python-3.15.3 where `./configure` ran once
(docs/ports.md says how: against musl, on the PC; only its Makefile's
object lists are read).  The OS's build (ports/python/python.dv) needs no PC tool:
this script only writes the lists that are committed.

What goes in:
- the core (LIBRARY_OBJS_OMIT_FROZEN without the built-in modules, which are
  listed below, and without dynamic loading: dynload_stub.c);
- the built-in modules: Setup.bootstrap's, plus the C modules below that need
  nothing outside the source tree and the OS (zlib from ports/zlib);
- the frozen modules (Makefile's FREEZE lines) and getpath;
- the standard library Lib/, without the GUI, IDLE, turtle demos, ensurepip's
  wheels and venv's Windows launchers, and a part of the test suite (TESTS).
"""
import os
import re
import subprocess
import sys

# built-in modules beyond Setup.bootstrap: (name, sources under Modules/, group)
EXTRA = [
    ("_asyncio", ["_asynciomodule.c"], "mod"),
    ("array", ["arraymodule.c"], "mod"),
    ("_bisect", ["_bisectmodule.c"], "mod"),
    ("_csv", ["_csv.c"], "mod"),
    ("_heapq", ["_heapqmodule.c"], "mod"),
    ("_json", ["_json.c"], "mod"),
    ("_lsprof", ["_lsprof.c", "rotatingtree.c"], "mod"),
    ("_math_integer", ["mathintegermodule.c"], "mod"),
    ("_pickle", ["_pickle.c"], "mod"),
    ("_queue", ["_queuemodule.c"], "mod"),
    ("_random", ["_randommodule.c"], "mod"),
    ("_struct", ["_struct.c"], "mod"),
    ("_zoneinfo", ["_zoneinfo.c"], "mod"),
    ("math", ["mathmodule.c"], "mod"),
    ("cmath", ["cmathmodule.c"], "mod"),
    ("_statistics", ["_statisticsmodule.c"], "mod"),
    ("binascii", ["binascii.c"], "mod"),
    ("unicodedata", ["unicodedata.c"], "mod"),
    ("fcntl", ["fcntlmodule.c"], "mod"),
    ("grp", ["grpmodule.c"], "mod"),
    ("mmap", ["mmapmodule.c"], "mod"),
    ("_posixsubprocess", ["_posixsubprocess.c"], "mod"),
    ("resource", ["resource.c"], "mod"),
    ("select", ["selectmodule.c"], "mod"),
    ("termios", ["termios.c"], "mod"),
    # sockets: the module is there (asyncio, pdb, doctest and so the tests import it); what works
    # is what the OS's socket calls give
    ("_socket", ["socketmodule.c"], "mod"),
    # the regression tests' window into the interpreter (CPython ships it as a shared module)
    ("_testinternalcapi", ["_testinternalcapi.c", "_testinternalcapi/test_lock.c", "_testinternalcapi/pytime.c",
                           "_testinternalcapi/set.c", "_testinternalcapi/test_critical_sections.c",
                           "_testinternalcapi/complex.c", "_testinternalcapi/interpreter.c",
                           "_testinternalcapi/tuple.c"], "mod"),
    ("_md5", ["md5module.c"], "hacl"),
    ("_sha1", ["sha1module.c"], "hacl"),
    ("_sha2", ["sha2module.c"], "hacl"),
    ("_sha3", ["sha3module.c"], "hacl"),
    ("_blake2", ["blake2module.c"], "hacl"),
    ("zlib", ["zlibmodule.c"], "zlib"),
]
# HACL* (the hash modules' library), without the SIMD variants (no vector types in the OS's compiler)
HACL = ["Hacl_Hash_MD5.c", "Hacl_Hash_SHA1.c", "Hacl_Hash_SHA2.c", "Hacl_Hash_SHA3.c",
        "Hacl_Hash_Blake2s.c", "Hacl_Hash_Blake2b.c", "Lib_Memzero0.c"]
# core files compiled with their own -D flags in python.dv (left out of PY_CORE_C)
SPECIAL = ["Modules/getpath.c", "Python/sysmodule.c", "Python/getplatform.c", "Python/frozen.c",
           "Modules/getbuildinfo.c"]
# Lib/ left out (top-level names)
LIB_SKIP = {"test", "idlelib", "tkinter", "turtledemo", "ensurepip", "__phello__.foo.py"}
LIB_SKIP_FILES = re.compile(r"(^venv/scripts/nt/|\.exe$|\.whl$|^turtle\.py$)")
# the part of the regression suite that ships (Lib/test/<name>.py or the package <name>/)
TESTS = """test_grammar test_int test_long test_float test_math test_cmath test_complex test_bool
test_string test_str test_bytes test_list test_dict test_set test_tuple test_slice test_range
test_sort test_unpack test_augassign test_with test_scope test_class test_generators test_exceptions
test_types test_fstring test_format test_print test_compile test_abc test_contextlib test_copy
test_operator test_functools test_itertools test_collections test_heapq test_bisect test_struct
test_array test_binascii test_base64 test_zlib test_json test_re test_textwrap test_difflib
test_fractions test_statistics test_random test_hashlib test_enum test_keywordonlyarg test_genexps
test_listcomps test_setcomps test_dictcomps test_raise test_baseexception test_global test_opcodes
test_pow test_strtod test_unary test_utf8source test_userdict test_userlist test_userstring
test_csv test_pickle test_bigmem test_isinstance test_iter test_property test_super test_patma""".split()
TEST_ALWAYS = ["__init__.py", "__main__.py", "regrtest.py", "support", "libregrtest",
               "pickletester.py", "string_tests.py", "list_tests.py", "seq_tests.py", "mapping_tests.py",
               "lock_tests.py", "test_math_property.py", "mathdata",
               "exception_hierarchy.txt",
               "randv2_32.pck", "randv2_64.pck", "randv3.pck", "test_json", "test_ast",
               "typinganndata", "tokenizedata", "data", "re_tests.py", "test_import/data/syntax_warnings.py",
               "picklecommon.py", "test_difflib_expect.html", "archivetestdata/README.md"]


def mkvars(src):
    out = subprocess.run(["make", "-s", "-C", src, "-f", "Makefile", "-f", "/dev/stdin", "dvprint"],
                         input=b"dvprint:\n\t@echo LIBRARY_OBJS_OMIT_FROZEN=$(LIBRARY_OBJS_OMIT_FROZEN)\n"
                               b"\t@echo MODOBJS=$(MODOBJS)\n",
                         capture_output=True, check=True).stdout.decode()
    v = {}
    for line in out.splitlines():
        k, _, val = line.partition("=")
        v[k] = val.split()
    return v


def bootstrap(src):
    mods = []
    static = False
    for line in open(os.path.join(src, "Modules", "Setup.bootstrap")):
        line = line.split("#")[0].strip()
        if not line:
            continue
        if line.startswith("*"):
            static = line == "*static*"
            continue
        if static and not line.startswith("@"):
            w = line.split()
            mods.append((w[0], w[1:], "mod"))
    return mods


def frozen(src):
    out = []
    mk = open(os.path.join(src, "Makefile")).read()
    for m in re.finditer(r"^\t\$\(FREEZE_MODULE(?:_BOOTSTRAP)?\) (\S+) \$\(srcdir\)/(\S+) Python/frozen_modules/", mk, re.M):
        if m.group(1) != "getpath":
            out.append("%s=%s" % (m.group(1), m.group(2)))
    return out


def lib_files(src):
    lib = os.path.join(src, "Lib")
    out = []
    for dp, dn, fn in os.walk(lib):
        dn.sort()
        rel = os.path.relpath(dp, lib)
        top = rel.split("/")[0]
        if top in LIB_SKIP or "__pycache__" in rel.split("/"):
            dn[:] = []
            continue
        for f in sorted(fn):
            r = f if rel == "." else rel + "/" + f
            if r in LIB_SKIP or LIB_SKIP_FILES.search(r):
                continue
            out.append(r)
    return out


def test_files(src):
    tdir = os.path.join(src, "Lib", "test")
    out = []
    for name in TEST_ALWAYS + TESTS:
        p = os.path.join(tdir, name)
        if os.path.isdir(p):
            for dp, dn, fn in os.walk(p):
                dn[:] = sorted(d for d in dn if d != "__pycache__")
                for f in sorted(fn):
                    out.append(os.path.relpath(os.path.join(dp, f), os.path.join(src, "Lib")))
        elif os.path.isfile(p):
            out.append("test/" + name)
        elif os.path.isfile(p + ".py"):
            out.append("test/" + name + ".py")
        else:
            sys.exit("gen-dv: no test %s" % name)
    return out


def dvlist(name, items):
    return "%s = \\\n    %s\n" % (name, " \\\n    ".join(items)) if items else "%s =\n" % name


def config_c(src, mods):
    t = open(os.path.join(src, "Modules", "config.c.in")).read()
    decl = "".join("extern PyObject* PyInit_%s(void);\n" % n for n, _, _ in mods)
    tab = "".join('    {"%s", PyInit_%s},\n' % (n, n) for n, _, _ in mods)
    t = t.replace("/* -- ADDMODULE MARKER 1 -- */", "/* -- ADDMODULE MARKER 1 -- */\n\n" + decl)
    t = t.replace("/* -- ADDMODULE MARKER 2 -- */", "/* -- ADDMODULE MARKER 2 -- */\n\n" + tab)
    return ("/* config.c -- DeviOS: CPython's table of built-in modules, made by\n"
            " * ports/python/gen-dv.py --config from Modules/config.c.in (what makesetup does). */\n" + t)


def sysconfigdata(pyconfig):
    """_sysconfigdata__linux_x86_64-linux-musl.py: what sysconfig.get_config_vars() reports"""
    v = {}
    for line in open(pyconfig):
        m = re.match(r"#define (\w+)(?: (.*?))?\s*(?:/\*.*)?$", line)
        if m and not m.group(1).startswith("Py_PYCONFIG_H"):
            val = (m.group(2) or "").strip()
            try:
                v[m.group(1)] = int(val, 0)
            except ValueError:
                v[m.group(1)] = val.strip('"')
    soabi = "cpython-315-x86_64-linux-musl"
    v.update({
        "ABIFLAGS": "", "AR": "ar", "ARFLAGS": "rcs", "CC": "cc", "CCSHARED": "", "CFLAGS": "-mlong-double-64",
        "CONFIG_ARGS": "DeviOS: hand-written pyconfig.h (ports/python)", "EXE": "", "EXT_SUFFIX": "." + soabi + ".so",
        "HOST_GNU_TYPE": "x86_64-pc-linux-musl", "LDLIBRARY": "libpython3.15.a", "LDSHARED": "cc -shared",
        "LIBDIR": "/usr/lib", "LIBDEST": "/usr/lib/python3.15", "LIBPL": "/usr/lib/python3.15/config-3.15-x86_64-linux-musl",
        "MACHDEP": "linux", "MULTIARCH": "x86_64-linux-musl", "OPT": "-DNDEBUG", "Py_DEBUG": 0, "Py_ENABLE_SHARED": 0,
        "Py_GIL_DISABLED": 0, "Py_TRACE_REFS": 0, "SHLIB_SUFFIX": ".so", "SOABI": soabi, "VERSION": "3.15",
        "WITH_DOC_STRINGS": 1, "BINDIR": "/usr/bin", "INCLUDEPY": "/usr/include/python3.15", "prefix": "/usr",
        "exec_prefix": "/usr", "platlibdir": "lib", "srcdir": "/usr/lib/python3.15/config-3.15-x86_64-linux-musl",
        "TZPATH": "/usr/share/zoneinfo", "PY_CFLAGS": "-mlong-double-64", "PY_CORE_CFLAGS": "-mlong-double-64 -DPy_BUILD_CORE",
    })
    out = ["# _sysconfigdata__linux_x86_64-linux-musl.py -- DeviOS: what sysconfig reports for the OS's\n",
           "# python3 (made by ports/python/gen-dv.py --sysconfig from ports/python/pyconfig.h; CPython's build makes it\n",
           "# with `python -m sysconfig --generate-posix-vars`, which needs its Makefile).\n",
           "build_time_vars = {\n"]
    out += ["    %r: %r,\n" % (k, v[k]) for k in sorted(v)]
    out.append("}\n")
    return "".join(out)


def main():
    src = sys.argv[1]
    mods = bootstrap(src) + EXTRA
    if sys.argv[2:] == ["--config"]:
        sys.stdout.write(config_c(src, mods))
        return
    if sys.argv[2:3] == ["--sysconfig"]:
        sys.stdout.write(sysconfigdata(sys.argv[3]))
        return
    v = mkvars(src)
    modsrc = set(o[:-2] + ".c" for o in v["MODOBJS"])
    for _, srcs, _ in mods:
        modsrc.update("Modules/" + s for s in srcs)
    core = []
    for o in v["LIBRARY_OBJS_OMIT_FROZEN"]:
        c = o[:-2] + ".c"
        if c in modsrc or c in SPECIAL or c == "Modules/config.c" or o == "Python/asm_trampoline.o":
            continue
        if c == "Python/dynload_shlib.c":
            c = "Python/dynload_stub.c"
        if not os.path.isfile(os.path.join(src, c)):
            sys.exit("gen-dv: no source for %s" % o)
        core.append(c)
    groups = {"mod": [], "hacl": [], "zlib": []}
    for _, srcs, g in mods:
        groups[g] += ["Modules/" + s for s in srcs]
    w = sys.stdout.write
    w("# python-lists.dv -- DeviOS: CPython 3.15.3's lists, made by\n"
      "# ports/python/gen-dv.py from a configured source tree.  Do not edit; rerun it.\n\n")
    w(dvlist("PY_CORE_C", core))
    w(dvlist("PY_SPECIAL_C", SPECIAL))
    w(dvlist("PY_MOD_C", groups["mod"]))
    w(dvlist("PY_HACLMOD_C", groups["hacl"]))
    w(dvlist("PY_ZLIBMOD_C", groups["zlib"]))
    w(dvlist("PY_HACL_C", ["Modules/_hacl/" + h for h in HACL]))
    w(dvlist("PY_MODULES", [n for n, _, _ in mods]))
    w(dvlist("PY_FROZEN", frozen(src)))
    lib = lib_files(src)
    w(dvlist("PY_LIB", lib))
    w(dvlist("PY_TESTLIB", test_files(src)))
    w(dvlist("PY_TESTS", TESTS))


if __name__ == "__main__":
    main()
