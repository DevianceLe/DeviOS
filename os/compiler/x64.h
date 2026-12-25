/* x64.h -- what the files of the -O0 code generator (x64.c, x64_enc.c, x64_expr.c) share */
#ifndef X64_H
#define X64_H

#include "cc64.h"
#include "opt.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define depth          x64_depth
#define load           x64_load
#define pop            x64_pop
#define push           x64_push
#define store          x64_store

enum { RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7,
       CC_S = 8, CC_P = 10, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };
typedef struct { uint32_t at; int lab; } Fix;

/* x64_enc.c */
extern int32_t *lpos;
extern int nlab, labcap;
extern Fix *fixes;
extern int nfix, fixcap;
void e8(int b);
void e32(uint32_t v);
uint32_t here(void);
int new_label(void);
void place(int l);
void jmp_to(int l);
void jcc_to(int cc, int l);
int is128(Type *t);
void rex(int w, int r, int x, int b, int force);
void modrm_mem(int reg, int base, int32_t disp);
void op_rr(int w, int opc, int reg, int rm);
void mov_rr(int dst, int src);
void grp(int w, int opc, int ext, int rm);
void load_mem(Type *t, int dst, int base, int32_t disp);
void store_mem(uint32_t sz, int src, int base, int32_t disp);
void lea_mem(int dst, int base, int32_t disp);
void mov_imm(int reg, long long v, int wide);
void push(int r);
void pop(int r);
void add_rsp(int32_t v);
void add_imm(int w, int32_t v);
int is_flt(Type *t);
void movq_xr(int x, int r);
void movq_rx(int r, int x, uint32_t sz);
void sse_rr(uint32_t sz, int w, int opc, int d, int s);
void ucomi(uint32_t sz, int a, int b);
void set_feq(int ne);
void test_rax(Type *t);
void setcc_rax(int cc);
void load_zx(int dst, int base, int32_t disp, uint32_t n);
void load_part(int dst, int base, int32_t disp, uint32_t n);
int sym_get(CcSym *s);
int sym_ref(CcSym *s);
const char *sec_name(const char *prefix, const char *name);
int str_target(int id, long long *add, int code);
void lea_rip_sym(int reg, int objsym, long long addend);
void lea_str(int reg, int id);
void cast(Type *from, Type *to);
void narrow(Type *t);
void load(Type *t);
void store(Type *t);
void copy_bytes(uint32_t n);
void load_bits(Field *f, int base);
void store_bits(Field *f);
Field *bitfield_of(Node *n);

/* x64_expr.c */
void gen_expr(Node *n);
void gen_asm(Node *n);

/* x64.c */
extern int cc_data_sections;
extern int sec_text, sec_data, sec_bss, sec_rodata;
extern int cs;
extern int depth;
extern int fn_realign;
extern int fn_stackop;
extern int32_t *str_off;
extern int *str_sec;
extern int *str_lc;
extern int sec_str;
extern int nlc;
extern const int argreg[6];
void xerr(Node *n, const char *a, const char *b, const char *c);
void gen_local_init(Node *n);
void gen_stmt(Node *n);

#endif
