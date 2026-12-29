/* dc_nobus.c -- the sound server (dc_pulse.c) without Discord's session bus and screen-sharing portal (dc_bus.c, dc_portal.c):  No
 * bus: nothing to wait on. */
#include "discord.h"

int bus_fds(struct dv_pollfd *q, int cap) { (void)q; (void)cap; return 0; }
void bus_ready(const struct dv_pollfd *q, int n) { (void)q; (void)n; }
