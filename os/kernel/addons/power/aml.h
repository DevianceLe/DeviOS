/* aml.h -- a small ACPI AML interpreter, for what Linux runs before S5 (aml.c).
 *
 * acpi.ko (power.c) reads the DSDT and the SSDTs into a namespace, evaluates
 * _PRW of the network cards' nodes and runs _TTS(5) and _PTS(5) before the
 * power-off. Everything
 * it needs from the machine comes through struct aml_io.
 *
 * Fail-safe: an opcode it does not know, a region space other than
 * SystemMemory, SystemIO and PCI_Config, an access outside a region, a loop
 * that does not end or a name that does not exist stops that evaluation
 * (aml_call returns -1 and aml_why says why); the namespace stays usable.
 * One session (aml_open .. aml_close) is single-threaded and allocates from
 * its own arena, which aml_close gives back in one piece. */
#ifndef AML_H
#define AML_H
#include <stdint.h>
#include <stddef.h>

/* Region spaces, as in the ACPI specification */
#define AML_SPACE_MEM  0
#define AML_SPACE_IO   1
#define AML_SPACE_PCI  2
#define AML_SPACE_EC   3              /* only with AML_WITH_EC and aml_set_ec (aml.c) */

/* A PCI configuration address for aml_io: segment 0, ECAM style */
#define AML_PCI_ADDR(bus, dev, fn, off) \
    (((uint64_t)(bus) << 20) | ((uint64_t)(dev) << 15) | ((uint64_t)(fn) << 12) | (uint64_t)(off))

/* The machine, as the host gives it.  rd/wr: bits is 8, 16, 32 or 64 (64 only for
 * memory); 0 done, anything else refused (the evaluation stops). */
struct aml_io {
    void *h;
    int  (*rd)(void *h, int space, uint64_t addr, int bits, uint64_t *val);
    int  (*wr)(void *h, int space, uint64_t addr, int bits, uint64_t val);
    void (*stall)(void *h, uint32_t us);              /* Stall and Sleep */
    void *(*alloc)(void *h, size_t n);                /* the arena's chunks */
    void (*release)(void *h, void *p);
};

struct aml;
struct aml_node;

struct aml_stats {
    uint32_t tables, nodes, load_errors;
    uint32_t reads, writes;                           /* region accesses since aml_open */
    uint32_t ops;                                     /* opcodes run by the last aml_call */
    uint32_t arena_kb;
};

struct aml *aml_open(const struct aml_io *io);
void aml_close(struct aml *a);
/* a DSDT or SSDT (the whole table with its header); the DSDT first.  0, or -1 (not AML) */
int  aml_load(struct aml *a, const void *table, uint32_t len);
/* an object by path ("\\_SB_.PCI0", "_PRW", "^RP09"), relative to scope (0: the root); 0 if absent */
struct aml_node *aml_find(struct aml *a, struct aml_node *scope, const char *path);
/* evaluate the object path under scope: a method with argc integer arguments, or a named value.
 * 1 done (*ret the integer result, 0 when it returned none or no integer), 0 absent, -1 failed (aml_why) */
int  aml_call(struct aml *a, struct aml_node *scope, const char *path, int argc, const uint64_t *argv, uint64_t *ret);
/* walk the method path under scope without running it: every branch, every method it names.  1 when nothing in
 * it can reach a region outside SystemMemory, SystemIO and PCI_Config, a field behind a Connection, Load or Fatal or
 * an opcode aml.c does not have; 0 absent; -1 otherwise (aml_why).  Run before a method that must not stop half done. */
int  aml_check(struct aml *a, struct aml_node *scope, const char *path);
/* the device's _PRW: *gpe the GPE number (-1 when it names a GPE block device), *sleep the deepest sleep state it
 * wakes from, power[0..*npower) its power resources.  1, 0 (no _PRW), -1 failed */
int  aml_prw(struct aml *a, struct aml_node *dev, int *gpe, int *sleep, struct aml_node **power, int *npower, int cap);
/* the device node of PCI function bus:dev.fn (found through the root bridges' _ADR, _BBN and the bridges'
 * bus numbers, read through aml_io); 0 when the tables do not name it */
struct aml_node *aml_pci_node(struct aml *a, int bus, int dev, int fn);
struct aml_node *aml_parent(struct aml_node *n);
/* "\\_SB_.PCI0.RP09.PXSX" into buf; its length */
int  aml_path(struct aml_node *n, char *buf, int cap);
const char *aml_why(struct aml *a);                   /* the last failure, "" if none */
const char *aml_load_why(struct aml *a);              /* the first problem while loading the tables, "" if none */
void aml_stats(struct aml *a, struct aml_stats *st);
/* probe mode (1): every write and every I/O port read is refused by aml.c itself, before aml_io */
void aml_set_probe(struct aml *a, int on);
#ifdef AML_WITH_EC
/* EmbeddedControl regions (space 3) reach aml_io as AML_SPACE_EC, address = the byte (0-255), bits 8; off by default */
void aml_set_ec(struct aml *a, int on);
#endif
#ifdef AML_WITH_NOTIFY
/* Notify(object, value) in the AML calls fn (not while aml_check walks); off by default (acpi.ko's OS mode, osmode.c) */
void aml_set_notify(struct aml *a, void (*fn)(struct aml *a, struct aml_node *n, uint64_t v));
#endif

#endif
