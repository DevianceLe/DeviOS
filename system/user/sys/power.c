/* power.c -- poweroff.  Linux reboot(2), LINUX_REBOOT_CMD_POWER_OFF: the kernel's safe shutdown. */
#include "sys.h"

int poweroff_main(int argc, char **argv)
{
    (void)argc; (void)argv;
    long rc = dv_syscall(169, 0xfee1deadL, 672274793L, 0x4321FEDCL, 0, 0, 0);
    if (rc) cmd_err("poweroff", 0, (int)rc);
    return rc != 0;
}
