# Licences

DeviOS is under the [MIT licence](../LICENSE). **The parts in this list are other people's work, or follow it closely, and keep their own licences.** Everything that
is not in the list was written for DeviOS.

A finished add-on or program has the strictest licence of what is in it: `kvm.ko`, `i219.ko`, `aqc113.ko`, `rtl81xx.ko`, `rtl8127.ko`, `ext4.ko`, `snd-hda.ko`, `sensors.ko` and `nvidia-uvm.ko` are under
the GPL as a whole. ext4 is also part of `kernel.bin` (its start image).

## Code

| Path | From | Licence |
|---|---|---|
| `kernel/addons/net/i219.c` | Linux 7.3, e1000e. (c) 1999-2018 Intel Corporation | GPL-2.0 |
| `kernel/addons/net/i219_hw.c` | the same | GPL-2.0 |
| `kernel/addons/net/aqc113.c` | Linux 7.3, atlantic. (c) 2014-2019 aQuantia Corporation, 2019-2020 Marvell International Ltd. | GPL-2.0-only |
| `kernel/addons/net/aqc113_hw.c` | the same | GPL-2.0-only |
| `kernel/addons/net/rtl8127_hw.c` | Linux 7.3, r8169 and the Realtek PHY driver. (c) 2002 ShuChen, 2003-2007 Francois Romieu and others; 2004 Freescale Semiconductor, Inc. | GPL-2.0-only |
| `kernel/addons/net/rtl8127.c` | DeviOS's driver around `rtl8127_hw.c`, which it includes | GPL-2.0-only |
| `kernel/addons/net/net_rtl.c` | `phy_setup`: Linux, r8169. (c) 2002 ShuChen, 2003-2007 Francois Romieu and others | GPL-2.0 |
| `kernel/addons/kvm/kvm_svm.c` | follows Linux, arch/x86/kvm/svm. (c) 2006 Qumranet, Inc., 2010 Red Hat, Inc. | GPL-2.0 |
| `kernel/addons/kvm/svm_hw.h` | names and numbers from Linux, asm/svm.h | GPL-2.0 |
| `kernel/addons/kvm/kvm_uapi.h` | Linux, linux/kvm.h and asm/kvm.h. (c) 2006 Qumranet, Inc. and others | GPL-2.0 WITH Linux-syscall-note |
| `kernel/addons/kvm/kvm_lapic.c` | follows Linux, arch/x86/kvm/lapic.c. (c) 2006 Qumranet, 2007 Novell, 2007 Intel, 2009 Red Hat; based on Xen 3.1, (c) 2004 Intel | GPL-2.0 |
| `kernel/addons/kvm/kvm_clock.c` | follows Linux's pvclock interface, by the KVM authors | GPL-2.0 |
| `kernel/addons/disk/ext4_dir.c` | the hash functions: Linux, fs/ext4/hash.c. (c) 2002 Theodore Ts'o; Daniel Phillips | GPL-2.0 |
| `kernel/ext4_int.h` | names of ext4's structures on the disk as in Linux's fs/ext4 | GPL-2.0 |
| `kernel/addons/sound/hda.c` | `realtek_init`: Linux, patch_realtek.c. (c) 2004 Kailang Yang, PeiSen Hou, Takashi Iwai | GPL-2.0-or-later |
| `kernel/addons/power/sensors.c` | follows Linux's k10temp and dell-smm-hwmon. (c) 2009 Clemens Ladisch, 2001 Massimo Dal Zotto, 2011 Jean Delvare, 2013-2020 Guenter Roeck, 2014-2015 Pali Rohar | GPL-2.0-or-later |
| `kernel/addons/power/sensors_coretemp.c` | follows Linux 6.12's coretemp. (c) 2007 Rudolf Marek | GPL-2.0-only |
| `kernel/addons/power/sensors_ite.c` | follows Linux's it87. (c) 2001 Chris Gauthron, 2005-2010 Jean Delvare | GPL-2.0-or-later |
| `kernel/addons/power/sensors_nct.c` | follows Linux 6.12's nct6775. (c) 2012 Guenter Roeck; from w83627ehf, (c) 2005-2012 Jean Delvare, 2006 Yuan Mu, Rudolf Marek, David Hubbard, Daniel J Blueman, 2010 Sheng-Yuan Huang; from w83627hf, (c) 2003 Mark Studebaker | GPL-2.0-or-later |
| `kernel/addons/gpu/` | follows Linux's amdgpu; `gpu_regs.h`, `gpu_gfxregs.h` and `gpu_gfxdata.h` are made from AMD's headers. (c) 2017 Advanced Micro Devices, Inc. | MIT ([text](licenses/MIT-AMD.txt)) |
| `kernel/addons/gpu/igfx*`, `kernel/addons/gpu/intelgfx.c` | register numbers, bit layouts and command encodings from Linux 6.12's i915. (c) 2003 Tungsten Graphics, Inc., Intel Corporation | MIT ([text](licenses/MIT-Intel.txt)) |
| `kernel/addons/wifi/ath10k*` | follows Linux's ath10k. (c) 2005-2011 Atheros Communications, 2011-2017 Qualcomm Atheros | ISC ([text](licenses/ISC-ath10k.txt)) |
| `kernel/addons/gpu/radeonhd.c` | register offsets, bit layouts and packet encodings of Linux's radeon driver. (c) Advanced Micro Devices, Inc., Red Hat Inc. | MIT ([text](licenses/MIT-AMD.txt)) |
| `kernel/addons/gpu/amdigpu.c` | register offsets and the IP discovery table's layout of Linux's amdgpu driver. (c) Advanced Micro Devices, Inc. | MIT ([text](licenses/MIT-AMD.txt)) |
| `kernel/addons/nvidia/` | written for DeviOS after NVIDIA's open GPU kernel modules 620.85.02 (its Linux layer, `nvidia-modeset-linux.c`, the class and method headers it compiles against); no file of NVIDIA's is in it. (c) NVIDIA Corporation & affiliates | MIT ([text](licenses/MIT-NVIDIA.txt)) |
| `kernel/addons/nvidia/uvm/` | a small Linux for NVIDIA's UVM module: Linux's names and structure shapes (linux/*.h, asm/*.h) as UVM uses them, and the shapes of NVIDIA's `nv-linux.h` and `nv-kthread-q-os.h` | MIT; Linux's names as in `kernel/ext4_int.h`: GPL-2.0 |
| `tools/nvidia/` | the build scripts are DeviOS's; the `.patch` files hold lines of NVIDIA's open GPU kernel modules 620.85.02. (c) NVIDIA Corporation & affiliates | MIT ([text](licenses/MIT-NVIDIA.txt)) |
| `kernel/addons/wifi/rtw89*` | a port of Linux 7.3's rtw89 (drivers/net/wireless/realtek/rtw89); `rtw89_defs.h` and `rtw89_hw.h` are made from its headers by `tools/rtw89/`. (c) 2019-2025 Realtek Corporation | GPL-2.0 OR BSD-3-Clause |
| `tools/rtw89/` | DeviOS's scripts that make the rtw89 port's headers from Linux's; they write Realtek's names and licence into them | GPL-2.0 OR BSD-3-Clause |
| `pkg/mod-rtw89.pkg` | the package of the rtw89 port | GPL-2.0 OR BSD-3-Clause |
| `kernel/addons/power/sensors_asus.c` | the fan curves as Linux's asus-wmi sets them (drivers/platform/x86/asus-wmi.c). (c) 2010 Intel Corporation, 2010-2011 Corentin Chary | GPL-2.0 |
| `user/bt/bt_intel.c` | written after Linux's btintel.c and btusb.c. (c) 2015 Intel Corporation; 2005-2008 Marcel Holtmann | GPL-2.0 |
| `user/include/dvwl_protocols.h` | Wayland's protocol descriptions | MIT ([text](licenses/MIT-Wayland.txt)) |
| `user/libdvwl/dvwl_protocols.c` | the same | MIT ([text](licenses/MIT-Wayland.txt)) |
| `ports/bash/` | `config.h`, `buildconf.h`, `pathnames.h`, `version.h` are GNU bash's, filled in for DeviOS. (c) 1987-2024 Free Software Foundation, Inc. | GPL-3.0-or-later ([text](licenses/GPL-3.0.txt)) |
| `ports/python/` | `config.c`, `pyconfig.h`, `_sysconfigdata.py` are CPython's, filled in for DeviOS. (c) 2001 Python Software Foundation | PSF-2.0 ([text](licenses/PSF-2.0.txt)) |
| `ports/musl/overlay/arch/x86_64/bits/float.h` | musl, changed. (c) 2005-2020 Rich Felker and others | MIT |

The text of the GPL, version 2: [licenses/GPL-2.0.txt](licenses/GPL-2.0.txt).

The Linux layer, the camera, sound and DRM devices use the numbers and the layout of structures of Linux's interface for programs, because Linux programs expect exactly
those. The code behind them is DeviOS's. `boot/efi/main.c` uses two facts from Linux about Intel chipsets and says where they stand.

## Data

| Path | From | Licence |
|---|---|---|
| `data/firmware/amdgpu/` | AMD's firmware for the Radeon Vega, unchanged, from linux-firmware | AMD's own, `LICENSE.amdgpu` beside it |
| `data/firmware/rtl_nic/` | Realtek's firmware for the RTL8127A network chip, unchanged, from linux-firmware | Realtek's own, `LICENSE.r8169` beside it |
| `data/firmware/ath10k/` | Qualcomm's firmware for the QCA9377 Wi-Fi card, unchanged, from linux-firmware | Qualcomm's own, `LICENSE.QualcommAtheros-ath10k` and the notice beside it |
| `data/firmware/intel/` | Intel's Bluetooth firmware (ibt-0041-0041), unchanged, from linux-firmware | Intel's own, `LICENCE.ibt_firmware` beside it |
| `data/firmware/rtw89/` | Realtek's firmware for the RTL8851B Wi-Fi chip, unchanged, from linux-firmware | Realtek's own, `LICENCE.rtlwifi_firmware.txt` beside it |
| `data/usr/share/fonts/` | Fira Sans, (c) 2012-2015 The Mozilla Foundation and Telefonica S.A.; Noto Sans Mono, (c) 2022 The Noto Project Authors; as pictures of the letters (`tools/mkfont.py`) | SIL Open Font License 1.1, `LICENSE.txt` there |
| `kernel/font_data.c` | Noto Sans Mono | SIL Open Font License 1.1 |
| `kernel/addons/boot/panic_font.c` | Noto Sans and Noto Sans Mono, (c) Google LLC | SIL Open Font License 1.1 |
| `tools/mkfont.py` | the script is DeviOS's; it names the fonts above | MIT |
| `data/etc/ssl/certs/ca-certificates.crt` | Mozilla's list of certificate authorities | MPL-2.0 ([text](licenses/MPL-2.0.txt)) |
| `data/etc/apk/keys/` | Alpine Linux's public keys, to check Alpine's packages with | MIT (alpine-keys) |
| `licenses/` | the texts themselves | |

## DeviOS's own pictures and sounds (MIT)

| Path | Made by |
|---|---|
| `docs/pictures/` | pictures of DeviOS's own screen |
| `data/pictures/wallpaper.bmp` | `tools/mkwallpaper.py` |
| `data/usr/share/wallpapers/` | `tools/mkwallpaper.py` |
| `data/usr/share/sounds/` | `tools/mksounds.py`, computed, no recordings |
| `data/usr/share/icons/` | `tools/mkicons.py`, `tools/mkchaticon.py`, `tools/mksolitaireicon.py`, `tools/mktaskicon.py`, `tools/mkjellyfinicon.py` |
| `data/usr/share/www/` | drawn for DeviOS |
| `tools/art/panic.png` | drawn for DeviOS |

## Not in this repository

- **Programs that DeviOS can install** (Firefox, Google Chrome, Discord, Telegram, Prism Launcher, Java, QEMU, Alpine Linux's packages): only the package recipes in `pkg/` and the starters are here, no
  program. Each keeps its maker's licence. DeviOS has no connection with their makers; the names are their trademarks.
- **musl, zlib, Python, git and bash:** `ports/` has DeviOS's build rules for them. `ports/fetch.sh` gets the sources from their own sites.
