/* sh.c -- /usr/bin/sh, so /bin/sh too (/bin is a link to /usr/bin).  It runs GNU bash when
 * that is installed (package bash), else dvsh, the built-in shell (app-terminal), with the words it was called with,
 * its own name among them: bash then knows that it was called as sh.  Until now the kernel made up a link of this kind.
 * A program and not a link, because which of the two is there changes with the packages, and because "#!/bin/sh" needs
 * a program file.  No library: the start is libdvsys's (dvsys_linux.c), the rest one system call. */
static long call(long nr, long a, long b, long c)
{
    long ret;
    __asm__ volatile ("syscall" : "=a"(ret) : "0"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory", "cc");
    return ret;
}
__attribute__((used))
void sh_start(long *sp)                 /* argc, argv..., 0, envp..., 0 */
{
    static const char no[] = "sh: no shell is installed: neither /usr/bin/bash nor /usr/bin/dvsh is there\n";
    long argv = (long)(sp + 1), envp = (long)(sp + sp[0] + 2);
    call(59, (long)"/usr/bin/bash", argv, envp);        /* execve comes back only when it failed */
    call(59, (long)"/usr/bin/dvsh", argv, envp);
    call(1, 2, (long)no, sizeof no - 1);
    call(231, 127, 0, 0);
}
/* xor ebp, ebp; mov rdi, rsp; and rsp, -16; call [rip + 1]; hlt */
struct start_stub { unsigned char code[16]; void (*entry)(long *); };
__attribute__((section(".text._start"), used))
const struct start_stub _start = {
    { 0x31, 0xED, 0x48, 0x89, 0xE7, 0x48, 0x83, 0xE4, 0xF0, 0xFF, 0x15, 0x01, 0x00, 0x00, 0x00, 0xF4 }, sh_start
};
