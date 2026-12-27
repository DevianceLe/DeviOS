/* modules.c -- modload, modunload, modreload, modlist, modinfo (/proc/modules, /proc/modset: kernel/module.c). */
#include "sys.h"
#include "module.h"         /* struct mod_info: a .ko file's own data */

#define MODULES "/proc/modules"
#define FILE_MAX (16u << 20)
enum { NAME, SIZE, USERS, USES, STATE, ADDRESS, VERSION, DEVICES, DMA, INSTANCE, WHY, FIELDS };       /* a module's line */

/* "CMD NAME" to the module loader: 0, or the exit status after saying what is wrong; the answer in *a */
static int order(int argc, char **argv, const char *shown, const char *cmd, char **a)
{
    int rc = sys_command(MODULES, cmd, a);
    if (rc && !*a) return sys_missing(argc, argv, MODULES, rc);
    char *e = strchr(*a, '\n');
    if (e) *e = 0;
    if (rc) p_dprintf(2, "%s: %s: %s\n", argv[0], shown, **a ? *a : kstrerror(rc));
    return rc ? 1 : 0;
}
static const char *full(const char *file, char *buf, size_t cap)
{
    if (p_abspath(file, buf, cap) < 0) strlcpy(buf, file, cap);
    return buf;
}

int modload_main(int argc, char **argv)
{
    char path[200], cmd[256], *a, *f[4];
    if (argc != 2 || argv[1][0] == '-') {
        p_dprintf(2, "usage: modload NAME | FILE.ko\n");
        return 2;
    }
    ksnprintf(cmd, sizeof cmd, "load %s", strchr(argv[1], '/') ? full(argv[1], path, sizeof path) : argv[1]);
    int rc = order(argc, argv, argv[1], cmd, &a);
    if (!rc && sys_split(a, ' ', f, 4) == 4) p_printf("loaded %s %s: %s bytes, %s devices\n", f[0], f[1], f[2], f[3]);
    return rc;
}

int modunload_main(int argc, char **argv)
{
    char cmd[256], *a;
    if (argc != 2 || argv[1][0] == '-') {
        p_dprintf(2, "usage: modunload NAME\n");
        return 2;
    }
    ksnprintf(cmd, sizeof cmd, "unload %s", argv[1]);
    return order(argc, argv, argv[1], cmd, &a);
}

int modreload_main(int argc, char **argv)
{
    char path[200], cmd[256], *a;
    int cold = argc > 1 && !strcmp(argv[1], "-c"), i = 1 + cold;
    if (argc < i + 1 || argc > i + 2 || argv[i][0] == '-') {
        p_dprintf(2, "usage: modreload [-c] NAME [FILE.ko]\n");
        return 2;
    }
    ksnprintf(cmd, sizeof cmd, "%s %s%s%s", cold ? "coldreload" : "reload", argv[i], argc == i + 2 ? " " : "",
              argc == i + 2 ? full(argv[i + 1], path, sizeof path) : "");
    int rc = order(argc, argv, argv[i], cmd, &a);
    if (!rc) p_printf("reloaded %s: %s\n", argv[i], a);
    return rc;
}

/* the value of a line "KEY value" of /proc/modset, in buf; "" without it */
static const char *modset(const char *key, char *buf, size_t cap)
{
    char *t = sys_text("/proc/modset", 0), *l;
    size_t n = strlen(key);
    buf[0] = 0;
    for (char *p = t; t && (l = sys_line(&p)); )
        if (!strncmp(l, key, n) && l[n] == ' ') strlcpy(buf, l + n + 1, cap);
    kmfree(t);
    return buf;
}

int modlist_main(int argc, char **argv)
{
    char *t, *s, *l, *f[FIELDS], b[32];
    unsigned long long img = 0, dma = 0;
    int rc = order(argc, argv, MODULES, "stat", &s), e;
    if (rc) return rc;
    if (s[0]) s[strlen(s)] = '\n';                 /* order() ended the first line */
    if (!(t = sys_text(MODULES, &e))) return sys_missing(argc, argv, MODULES, e);
    p_printf("%-10s %-8s %8s %5s %-6s %-5s %-24s %s\n", "Module", "Version", "Bytes", "Refs", "State", "Inst",
             "Devices", "Uses");
    for (char *p = t; (l = sys_line(&p)); ) {
        if (sys_split(l, ' ', f, FIELDS) <= INSTANCE) continue;
        unsigned long long size = kstrtoull(f[SIZE], 0, 10), d = kstrtoull(f[DMA], 0, 10);
        int dead = !strcmp(f[STATE], "Dead");
        p_printf("%-10s %-8s %8llu %5s %-6s %-5s %-24s %s\n", f[NAME], f[VERSION], size + d, f[USERS],
                 dead ? "dead" : !strcmp(f[STATE], "Live") ? "live" : "start", f[INSTANCE], f[DEVICES], f[USES]);
        if (dead) p_printf("           crashed: %s\n", f[WHY]);
        img += size;
        dma += d;
    }
    char *memory = 0;
    for (char *p = s; (l = sys_line(&p)); ) {
        if (!strncmp(l, "memory ", 7)) { memory = l; continue; }
        int n = sys_split(l, ' ', f, 7);
        if (n == 7 && !strcmp(f[0], "core"))
            p_printf("core ABI %s, %s exports + %s added; loads %s, unloads %s, reloads %s, crashes %s\n",
                     modset("abi", b, sizeof b), f[1], f[2], f[3], f[4], f[5], f[6]);
        else if (n == 4 && !strcmp(f[0], "kept"))
            p_printf("%s: live module, %s earlier versions kept in memory (%s bytes)\n", f[1], f[2], f[3]);
    }
    if (argc > 1 && memory && sys_split(memory, ' ', f, 7) == 7)
        p_printf("memory: module images %llu, module DMA %llu, DMA pool used %s of %s, heap used %s bytes "
                 "(%s allocs, %s frees, %ld live), module file copies %s\n", img, dma, f[1], f[2], f[3], f[4], f[5],
                 kstrtol(f[4], 0, 10) - kstrtol(f[5], 0, 10), f[6]);
    return 0;
}

/* ------------------------------------------------------------ modinfo: a .ko file's own data */
struct ehdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct shdr {
    uint32_t name, type;
    uint64_t flags, addr, offset, size;
    uint32_t link, info;
    uint64_t addralign, entsize;
};
enum { SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3, SHT_NOBITS = 8, SHT_REL = 9 };
#define STR_OK(a) (memchr(a, 0, sizeof(a)) != 0)

/* the checks and the words of the loader's elf_parse (kernel/module.c): what is wrong, or 0 */
static const char *metadata(const uint8_t *b, size_t len, const struct mod_info **out)
{
    static char msg[80];
    const struct ehdr *h = (const struct ehdr *)b;
    int info = -1, symtab = 0;
    if (len < sizeof *h || memcmp(h->ident, "\177ELF", 4)) return "not an ELF file";
    if (h->ident[4] != 2 || h->ident[5] != 1 || h->type != 1 || h->machine != 62) return "not an x86-64 relocatable object (.ko)";
    if (h->shentsize != sizeof(struct shdr) || !h->shnum || h->shoff > len ||
        (uint64_t)h->shnum * sizeof(struct shdr) > len - h->shoff || h->shstrndx >= h->shnum) return "bad section table";
    const struct shdr *sh = (const struct shdr *)(b + h->shoff), *ss = &sh[h->shstrndx];
    for (int i = 0; i < h->shnum; i++)
        if (sh[i].type != SHT_NOBITS && sh[i].type != 0 && (sh[i].offset > len || sh[i].size > len - sh[i].offset)) {
            ksnprintf(msg, sizeof msg, "section %d runs past the end of the file", i);
            return msg;
        }
    if (ss->type != SHT_STRTAB || !ss->size || b[ss->offset + ss->size - 1]) return "bad section names";
    for (int i = 0; i < h->shnum; i++) {
        if (sh[i].name < ss->size && !strcmp((const char *)b + ss->offset + sh[i].name, ".modinfo")) info = i;
        if (sh[i].type == SHT_SYMTAB && symtab++) return "more than one symbol table";
        if (sh[i].type == SHT_REL) return "REL relocations (only RELA is supported)";
    }
    if (info < 0 || sh[info].type != SHT_PROGBITS || sh[info].size < sizeof(struct mod_info)) return "no .modinfo: not a DeviOS module";
    const struct mod_info *mi = (const struct mod_info *)(b + sh[info].offset);
    if (mi->magic != MOD_MAGIC || mi->info_version != MOD_INFO_VERSION) {
        ksnprintf(msg, sizeof msg, "unknown .modinfo (magic %08x version %u)", mi->magic, mi->info_version);
        return msg;
    }
    if (!STR_OK(mi->abi) || !STR_OK(mi->name) || !mi->name[0] || !STR_OK(mi->version) || !STR_OK(mi->desc) ||
        !STR_OK(mi->depends) || mi->npci > MOD_MAX_PCI || mi->nusb > MOD_MAX_USB) return "malformed .modinfo";
    for (const char *c = mi->name; *c; c++) if (!k_isalnum(*c) && *c != '_' && *c != '-') return "bad module name";
    if (!symtab) return "no symbol table";
    *out = mi;
    return 0;
}

/* where the loader finds NAME: NAME.ko in its folder, else the file there that says it is NAME */
static int find_file(const char *name, const char *dir, char *path, size_t cap)
{
    struct vfs_stat st;
    struct vfs_dirent de;
    int found = 0;
    ksnprintf(path, cap, "%s/%s.ko", dir, name);
    if (!vfs_stat(path, &st)) return 1;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, 0);
    while (d && !found && vfs_readdir(d, &de) == 1) {
        size_t l = strlen(de.name), len;
        const struct mod_info *mi;
        void *b;
        if (l < 4 || strcmp(de.name + l - 3, ".ko")) continue;
        ksnprintf(path, cap, "%s/%s", dir, de.name);
        if (vfs_read_all(path, &b, &len, FILE_MAX) < 0) continue;
        found = !metadata(b, len, &mi) && !strcmp(mi->name, name);
        kmfree(b);
    }
    if (d) vfs_close(d);
    return found;
}

int modinfo_main(int argc, char **argv)
{
    char path[200], dir[96], abi[32];
    const struct mod_info *mi;
    void *b;
    size_t len;
    if (argc != 2 || argv[1][0] == '-') {
        p_dprintf(2, "usage: modinfo NAME | FILE.ko\n");
        return 2;
    }
    if (strchr(argv[1], '/')) full(argv[1], path, sizeof path);
    else if (!(modset("kept", dir, sizeof dir)[0] && find_file(argv[1], dir, path, sizeof path)) &&
             !find_file(argv[1], modset("dir", dir, sizeof dir), path, sizeof path)) {
        p_dprintf(2, "modinfo: no module %s in %s\n", argv[1], dir);
        return 1;
    }
    int rc = vfs_read_all(path, &b, &len, FILE_MAX);
    if (rc < 0) {
        p_dprintf(2, "modinfo: %s: %s\n", path, kstrerror(rc));
        return 1;
    }
    const char *bad = metadata(b, len, &mi);
    if (bad) {
        p_dprintf(2, "modinfo: %s: %s\n", path, bad);
        return 1;
    }
    p_printf("file:        %s (%llu bytes)\nname:        %s\nversion:     %s\ndescription: %s\n", path,
             (unsigned long long)len, mi->name, mi->version, mi->desc);
    p_printf("abi:         %s%s\ndepends:     %s\nstate:       save/load, version %u\n", mi->abi,
             strcmp(mi->abi, modset("abi", abi, sizeof abi)) ? " (NOT this core's)" : "", mi->depends[0] ? mi->depends : "-",
             mi->state_version);
    for (int i = 0; i < mi->npci; i++)
        p_printf("pci:         %04x:%04x class %02x:%02x\n", mi->pci[i].vendor, mi->pci[i].device,
                 mi->pci[i].class_code, mi->pci[i].subclass);
    for (int i = 0; i < mi->nusb; i++)
        p_printf("usb:         %04x:%04x class %02x:%02x\n", mi->usb[i].vendor, mi->usb[i].product,
                 mi->usb[i].class_code, mi->usb[i].subclass);
    return 0;
}
