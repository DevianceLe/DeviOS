/* net_why.c -- part of net.ko (net_mod.c includes it): a network that does not come up says why, and what was tried once is
 * tried again. 
 *
 *   cat /proc/netwhy     a line for each interface: the step that it waits for, or "works".
 *                        ifconfig and Settings > Network show it.  No addresses, no names.
 *
 * Tried again here:  the DHCP client is asked again when there is a link and no address (its event may have been lost);
 * in netd.c:         a dv-netd that has not asked for anything for 2 minutes is ended and started again;
 * in the driver:     everything from the card's reset on (aqc113.c, no_net). */
static uint64_t why_since[NET_IF_MAX], why_next[NET_IF_MAX];  /* a link and no address: since when, when DHCP is asked again */

static void why_tick(uint64_t now)                           /* with the link states, twice a second */
{
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        if (!n->drv || !n->admin_up || !n->i.link_up || n->static_cfg || n->i.configured) { why_since[i] = 0; continue; }
        if (!why_since[i]) { why_since[i] = now; why_next[i] = now + 40000; continue; }
        if (now < why_next[i]) continue;
        why_next[i] = now + 300000;
        klog(KLOG_WARN, "net: %s has a link but no address for %u s: asking again%s", n->i.name, (uint32_t)(now - why_since[i]) / 1000, netd_up() ? "" : " (dv-netd is NOT there)");
        netd_if_event(n, NCI_BACK);
    }
}

static void why_text(struct ptext *t)
{
    uint64_t now = clock_ms();
    for (int i = 0; i < netp_nifs; i++) {
        struct netp_if *n = &netp_ifs[i];
        char s[200], f[48];
        s[0] = 0;
        ksnprintf(f, sizeof f, "%s_state", n->i.driver);
        const void *fn = n->drv ? mod_symbol(f) : 0;
        if (fn && mod_call(n->owner, fn, (long)(uintptr_t)n, (long)(uintptr_t)s, sizeof s, 0) <= 0) s[0] = 0;
        ptext_printf(t, "%s: ", n->i.name);
        if (!n->drv) ptext_printf(t, "its driver does not run\n");
        else if (!n->admin_up) ptext_printf(t, "turned off\n");
        else if (!n->i.link_up) ptext_printf(t, "%s\n", s[0] ? s : "no link: is the cable in, and the other end on?");
        else if (!n->i.configured && !netd_up()) ptext_printf(t, "a link, but dv-netd, which gets the address, does not run\n");
        else if (!n->i.configured) ptext_printf(t, "a link, but no address from the router for %u s%s%s\n", why_since[i] ? (uint32_t)(now - why_since[i]) / 1000 : 0, s[0] ? "; " : "", s);
        else if (n->i.gateway && !netp_arp_lookup(n, n->i.gateway, 0)) ptext_printf(t, "a link and an address, but the router is not heard\n");
        else ptext_printf(t, "works\n");
    }
    if (!netp_nifs) ptext_printf(t, "no network card with a driver was found\n");
}

static struct ptext_file why_file;
/* net_mod.c, at every start: the functions are this version's */
NL_PT_TEXT(why_text, why_text_nl)                       /* smp-net: with the network's lock (net_lock.c) */
static void why_start(struct module *self)
{
    why_file.path = "/proc/netwhy";
    why_file.text = why_text_nl;
    ptext_add(&why_file, self);
}
