"""ourchips.py FOLDER -- the core of NVIDIA's driver with the firmware tables of our chips only (docs/nvidia.md, "The
cards").

Our chips: GB20x (GB206: the RTX 5060 Ti and the RTX 5060 Laptop GPU) and AD10x (AD107: the RTX 4060).  An AD10x takes
the tables named _AD102 and _AD10X (NVIDIA's lists in generated/g_kernel_gsp_nvoc.c give AD102 to AD107 the same ones).

FOLDER is src/nvidia of a copy of its source.  Every generated/g_bindata_*.c holds one table and the function that hands
it out; for a chip that is not ours the file becomes that function alone, answering "none", and EMPTY PLACES IN THE LIST:
g_bindata.c puts the entries of all files into one list and finds them by a fixed number (__idx_...), so a file that
leaves without its places gives every later table the wrong data (the second test PC, an image of "3.1 GB").  The core
then takes 8 MB instead of 15 MB of memory, below what an add-on of DeviOS may have; the AD10x tables add about 0.1 MB."""
import glob, os, re, sys
KEEP = re.compile(r"_(GB202|GB20X|GB206|AD102|AD10X|IMPL)$")
d = os.path.join(sys.argv[1], "generated")
cut = kept = 0
for f in sorted(glob.glob(d + "/g_bindata_*GetBinArchive*.c")):
    s = open(f).read()
    if s.startswith("/* onlygb20x") or s.startswith("/* ourchips"):
        cut += 1
        continue
    m = re.search(r"const\s+BINDATA_ARCHIVE\s*\*\s*(\w+)\s*\(\s*(?:struct\s+)?(\w+)\s*\*\s*\w*\s*\)", s)
    if not m:
        sys.exit("ourchips: no function in " + f)
    if KEEP.search(m[1]) or m[1].startswith("ksec2"):
        kept += 1
        continue
    names = re.findall(r"^BINDATA_STORAGE_PVT (\w+_storage_pvt);$", s, re.M)
    places = len(re.findall(r"^#if defined\(BINDATA_INCLUDE_STORAGE_PVT_DEFN\)$", s, re.M))
    if not names or places != len(names):
        sys.exit("ourchips: %d places and %d names in %s" % (places, len(names), f))
    open(f, "w").write("/* ourchips.py: no table for this chip */\n"
                       "#if defined(BINDATA_INCLUDE_STORAGE_PVT_DECL)\n" + "".join("BINDATA_STORAGE_PVT %s;\n" % n for n in names) + "#endif\n"
                       "#if defined(BINDATA_INCLUDE_STORAGE_PVT_DEFN)\n" + "{ 0, 0, 0, 0, 0 },\n" * places + "#endif\n"
                       "#if defined(BINDATA_INCLUDE_FUNCTION)\n"
                       "const BINDATA_ARCHIVE *%s(struct %s *p) { return NULL; }\n#endif\n" % (m[1], m[2]))
    cut += 1
print("ourchips: %d tables kept, %d left out" % (kept, cut))
