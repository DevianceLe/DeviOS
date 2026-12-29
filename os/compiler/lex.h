/* lex.h -- what the preprocessor (pp.c, pp_dir.c) and the lexer (lex.c) share: byte buffers, the pp-tokens */
#ifndef LEX_H
#define LEX_H

#include "cc.h"
#include "util.h"

static inline int isidch(char c)
{ return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'; }
static inline int isidst(char c)
{ return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'; }
static inline int isdig(char c) { return c>='0'&&c<='9'; }

typedef struct { char *d; uint32_t n, cap; } Buf;       /* a growable byte buffer */

#define MAXFILES 4096

enum { PK_EOF = 0, PK_IDENT, PK_NUM, PK_STR, PK_CHAR, PK_PUNCT, PK_OTHER,
       PK_PACK };      /* a #pragma pack line: s = its text, n = the new value */
enum { PB_NONE = 0, PB_FILE, PB_LINE, PB_DATE, PB_TIME, PB_COUNTER, PB_BASE_FILE, PB_PRAGMA, PB_HAS };

typedef struct PMacro PMacro;
typedef struct PHide PHide;
typedef struct PTok PTok;

struct PHide { PMacro *m; PHide *next; };

struct PTok {
    int kind;          /* PK_* */
    const char *s;     /* spelling (not NUL-terminated) */
    uint32_t n;
    int bol;           /* first token of a line */
    int space;         /* whitespace before it */
    int file;          /* pp_files index */
    int line;
    PHide *hs;         /* hideset: macros it may not expand again */
    PTok *next;
};

struct PMacro {
    const char *name;
    uint32_t nl;
    int func;              /* function-like */
    int nparams;           /* including the variadic one */
    int variadic;          /* the last parameter takes the rest (...) */
    const char **pname;
    uint32_t *pnl;
    PTok *body;            /* 0-terminated list */
    int builtin;           /* PB_* */
    int defined;
    PMacro *hnext;
};

#define PP_MAXOPT 256
#define PP_MAXINC 64
#define PP_MAXONCE 256

/* pp.c */
extern const char *pp_files[MAXFILES];
extern int pp_nfiles;
extern int pp_optkind[PP_MAXOPT];
extern const char *pp_opttext[PP_MAXOPT];
extern int pp_nopt;
extern const char *pp_incdirs[PP_MAXINC];
extern int pp_ninc;
extern const char *pp_afterdirs[PP_MAXINC];
extern int pp_nafter;
extern const char *pp_sysdirs[PP_MAXINC];
extern int pp_nsys;
extern const char *pp_once[PP_MAXONCE];
extern int pp_nonce;
extern int pp_counter;
extern int pp_depth_inc;
extern int pp_in_if;
char *mkpath(const char *dir, const char *file, uint32_t fl);
PMacro *pm_find(const char *s, uint32_t n);
PMacro *pm_get(const char *s, uint32_t n);
void pm_reset(void);
PTok *pt_new(int kind, const char *s, uint32_t n, int file, int line);
PTok *pt_copy(PTok *o);
PTok *pt_eof(int file, int line);
int pt_is(PTok *t, const char *p);
int pt_ident(PTok *t, const char *p);
char *pt_str(PTok *t);
const char *pp_fname(int f);
void pp_err(PTok *t, const char *a, const char *b, const char *c);
const char *cxx_suffix(const char *p);
PTok *pp_tokenize(const char *text, int fidx);
char *pp_readfile(const char *path);
/* (fleetbuild) told of every file the preprocessor reads (found 1) or looks for and does not find (found 0) */
extern void (*pp_trace)(const char *path, int found);
char *pp_dirname(const char *path);
char *pp_join(const char *dir, const char *f, uint32_t fl);
int pp_file_add(const char *name);
PTok *pp_copy_range(PTok *t, PTok *end, PTok *where);
PTok *pp_expand_all(PTok *t);
int pp_param(PMacro *m, PTok *t);
char *pp_quote(const char *s);
int pp_expand(PTok **rest);

/* pp_dir.c */
PTok *pp_unit(const char *src);

/* lex.c */
void buf_grow(Buf *b);
static inline void buf_putc(Buf *b, char c)
{ if (b->n + 1 > b->cap) buf_grow(b); b->d[b->n++] = c; }
void buf_puts(Buf *b, const char *s, uint32_t n);
void buf_z(Buf *b);
void buf_num(Buf *b, uint32_t v);
int hexval(char c);
uint32_t escape64(const char **sp);
int lit_prefix(const char *s, uint32_t *plen);
long long lit_charval(const char *s, uint32_t n, int enc, uint32_t *nunits);

#endif
