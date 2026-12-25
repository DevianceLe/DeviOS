// DeviOS: Firefox's defaults on DeviOS.
// Pace frames with Firefox's own 60 Hz timer, not the compositor's frame callbacks (smooth video).
pref("widget.wayland.vsync.enabled", false);
// Sound through ALSA (/dev/snd, the kernel's mixer; /etc/asound.conf).
pref("media.cubeb.backend", "alsa");
// One title bar: DeviOS's own window frame, the tab strip below it (Firefox otherwise draws its
// tabs and its own window buttons in a title bar of its own). Customize > "Title Bar" is this pref.
pref("browser.tabs.inTitlebar", 0);
// 200 ms of sound queued for the card, not 100: a pause of the CPUs up to about 150 ms (a busy disk, more threads
// than CPUs) is not heard.  Firefox reckons the longer delay into its clock, so picture and sound stay together.
pref("media.cubeb_latency_playback_ms", 200);
