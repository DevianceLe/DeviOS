# Fans and temperatures

What DeviOS reads of a computer's temperatures and fans, which fans it can set, and how it keeps that safe. Read this if
you want to know whether DeviOS sees your fans, want quieter or louder fans, or work on the sensors code.

The parts: the add-on `sensors` (`../kernel/addons/power/sensors.c` and its parts for each chip), the power service
`dv-power` (`../user/power/dv_power.c`, the levels of each mode in `../user/power/fanpolicy.h`), and the core's thermal
guard (`../kernel/fanguard.c`).

DeviOS knows a few families of chips, listed below. The control parts were written against the chips' documented
registers and Linux's drivers, and checked against software stand-ins; each has run on only one or a few computers.
**When DeviOS does not know a computer's fans, it leaves them to the BIOS**, which is what most computers need anyway.

## Using it

| Where | What it shows |
|---|---|
| Taskbar | `37°C · 1004/808 rpm`; its tooltip every sensor and fan by name; its menu the fan modes this computer offers |
| Settings > Power | the fan mode (only the ones offered), the manual level, each fan's speed, the processor's temperature |
| Task Manager > Performance | "Heat" and "Fans": every fan's speed, the first two drawn by name, the mode |
| Terminal | `sensors`, `sensors fan MODE`, `sensors curve`, `lights` |

```
sensors                                  every temperature and fan, and the mode
sensors fan auto|quiet|normal|max        choose a mode (kept)
sensors fan manual low|high              a fixed level (off only where the computer offers it)
sensors hot N                            the temperature from which every mode but auto runs at full (default 85)
sensors curve                            the learned fan curves
sensors curve learn                      measure them (about a minute, loud)
sensors gpu [curve]                      what was seen of the graphics card's fans
lights [kbd LEVEL | timeout SECONDS]     a Dell laptop's keyboard light
```

### The modes

| Mode | What the fans do |
|---|---|
| auto | the BIOS (or the board, or the laptop's controller) runs them, exactly as it was set up; DeviOS writes nothing |
| quiet | off below 55 °C, low from 60 °C; where no fan may stop (below), off means low |
| normal | low, high from 75 °C, back to low under 70 °C |
| max | high |
| manual | the level you chose; off and low are lifted to low from 60 °C and to high from 70 °C, each until 10 degrees lower |

Every mode but auto runs at full speed from 85 °C (`sensors hot N`) until the processor is 10 degrees cooler; the board chips'
own code does the same at 85 °C, until under 80. The modes are only offered where DeviOS can set the fans; elsewhere the
menu shows the speeds and "auto".

Your choice (taskbar, Settings, `sensors fan`) is kept in `/etc/devios/sensors.conf` and wins over a power plan's (Saver:
quiet, Balanced: auto, Performance: normal).

### Settings

In `/etc/devios/cmdline`:

| Setting | What it does |
|---|---|
| `sensors.smm=0` | never calls Dell's firmware (no SMI): no Dell fans, sensors or keyboard light |
| `sensors.sio=0` | leaves the board's Super I/O chip and an ASUS laptop's controller alone |
| `sensors.itefan=0` | reads an ITE chip's fans, sets nothing |
| `sensors.asusfan=0` | reads an ASUS laptop's fans, sets nothing |
| `sensors.asuscurves=1` | an ASUS laptop: the custom fan curves (low and high) instead of the full-speed switch; they move the power limits on some models (below) |
| `sensors.crit=N` | the core's failsafe temperature (default 95) |
| `sensors.poweroff=N` | the core's power-off temperature (default 105) |

## What DeviOS knows

### Processor temperature

| Processor | Source |
|---|---|
| AMD Zen (families 17h, 19h, 1Ah) | Tctl from SMN 0x59800 through the host bridge, as Linux's k10temp; Tdie for the few desktop parts with an offset |
| Intel | the digital thermal sensor of the package and of each core, as Linux's coretemp |
| AMD FX and older | the board's ITE chip's CPU input (AMD's TSI, else its thermal diode), where there is one; the FX's own Tctl is shown beside it but not used |
| Dell | Dell's own sensors are listed too; one of type CPU gives the figure when there is no other |

### Fans

| Family | DeviOS reads | DeviOS sets | Auto means |
|---|---|---|---|
| **Dell desktops and laptops** (Dell's SMM interface, as Linux's dell-smm-hwmon) | each fan, named by the BIOS ("Processor Fan", "Motherboard Fan" ...), else by its place; Dell's temperature sensors | low and high on each fan; no Dell fan is ever stopped | the BIOS's; on a Dell model whose BIOS never takes the fans back after a level was set, DeviOS's own curve until the next restart (low, high from 70 °C until under 60) |
| **Boards with a Nuvoton NCT6791D to NCT6799D** Super I/O | fans 1 to 7 by the chip's inputs, the board's temperatures, the source each fan output follows | low (the board's own SmartFan IV curve with lowered duties, run by the chip itself) and high (full speed); nothing is stopped | the board's own settings, every byte as it was |
| **Boards with an ITE IT8721F or IT8728F** | fans 1 to 5, the board's temperatures | low (40 %) and high (100 %) on each output the board runs automatically | the board's own curve, every byte as it was |
| **Some ASUS laptops** (ASUS's WMI interface, as Linux's asus-wmi; fan speeds from the embedded controller) | CPU, GPU and middle fans | max: the fans' full-speed switch, nothing else (custom curves only with `sensors.asuscurves=1`, below); nothing is stopped | the controller's own curves (the switches off) |
| **Graphics cards** | NVIDIA: chip and memory temperature, each cooler's rpm; Radeon Vega (Raven): the chip's temperature | nothing | the card's own firmware |

Other computers: DeviOS shows the processor's temperature and leaves the fans to the BIOS. A Dell laptop's keyboard light is
asked only on a portable chassis (`lights`).

## Safety

- **A processor fan is never stopped.** Where a mode says off (quiet when cool, manual off), the processor's fan runs at low.
  On Dell computers, the board chips and ASUS laptops off means low for every fan, and manual off is not offered.
- **No temperature reading: nothing is set**, and the BIOS keeps the fans (after a start, a reload or a crash too).
- **No word from dv-power for 10 s, a fan that stops reading, or a fan that reads 0 rpm** while its level should turn it: the
  fans go back to the BIOS (the board, the controller) until the mode changes, with one log line.
- **The core's failsafe** (`../kernel/fanguard.c`), with no daemon needed: from 95 °C (`sensors.crit=`) every processor runs at
  its slowest speed with boost off and the fans run at full; from 105 °C on two readings in a row (`sensors.poweroff=`) the
  computer powers off cleanly.
- **On exit** (shutdown, restart, panic, the add-on gone for 10 s) the core's guard gives Dell fans back to the BIOS; where the
  BIOS takes nothing back it leaves them at high. The board chips and ASUS laptops are given back by the add-on at auto, at
  unload, without a temperature, without dv-power for 10 s, and when a shutdown starts. What a crash may leave behind there
  (full speed, or the lowered curve the chip runs by itself, or a curve with 100 % from 80 °C) still speeds up with the heat.
- **Every write is read back**; one that differs gives every output back.
- **Before the first write** the chip's settings are saved (for the Super I/O chips in `/tmp/.sensors-nct` and
  `/tmp/.sensors-it87`, gone at a restart; for ASUS laptops in `/var/lib/devios/asusfans.state`). The instance that starts
  after a crash puts them back first.
- No power limit, clock or graphics card setting is ever changed.

## Fan curves

`sensors curve learn` measures each fan DeviOS sets and writes `/var/lib/devios/fancurves.json`; `sensors curve` prints it.
It is loud and takes about a minute (on a Dell about four). It stops early at 80 °C (Dell: 90 °C), when a fan stops
reading, or when a shutdown starts, and puts everything back.

| Family | What is measured |
|---|---|
| Dell | 1. the BIOS's own curve, observed: 10 s idle, every processor busy for at most 90 s (stopped at 85 °C), 30 s idle, the temperature and each fan every 2 s; 2. low, then high, each held until the speeds settle. `sensors curve learn observed` does only step 1 and sets no level. |
| Nuvoton | every output at 100, 98, 95, 90, 80, 65, 50, 40, 30, 25 and 20 % in manual mode, each held until the speed settles; a fan that falls under 200 rpm goes back to full |
| ITE | each output at 100, 85, 70, 55, 40 and 30 % |
| ASUS laptops | flat curves at 100, 90 ... 20 %, never under the firmware's lowest running duty |
| Graphics cards | nothing is driven: every 2 s the temperature and each fan's rpm go into one bin per degree, so the card's curve fills in as it works |

The file holds, per fan, the board's or firmware's own curve (`firmware_curve`, with `firmware_curve_source`), the measured
duty-to-rpm pairs, `max_rpm`, the lowest duty at which the fan still turns (`min_duty_spinning`), and for the Nuvoton chips
`full_duty`. The next start reads two things back: a Nuvoton fan's floor for low (`min_duty_spinning` plus 10 points), and a
fan that turned faster below 100 % than at 100 % (some do) gets that duty for high.

## How it works

The add-on polls every 2 s on CPU 0. It binds the host bridge of any vendor; when it finds no sensor at all it binds nothing
and the taskbar shows nothing.

### What it publishes

- **`/sys/class/hwmon/hwmon0`**, as Linux's: `temp1_input` the processor's figure; on Intel `tempN_label` and `tempN_input`
  for each core; `fanN_input` and `fanN_label`. N is the Dell fan's number or the board chip's input, so a board's fans need
  not start at 1. A fan whose speed did not read gives an error, never a 0 (0 rpm is a fan that stands still).
- **`/proc/sensors`**: line 1 is the taskbar's short text, then a line per sensor (the tooltip), then lines for programs:
  `@cpu` and `@fanchip` (the source as Linux names the chip: `k10temp`, `coretemp`, `dell_smm`, `nct6791` ... `nct6799`,
  `it8721`, `asus`), `@fan MODE NOW HOT MANUAL DAEMON`, `@fanmodes`, `@fanlevels`, `@fanlevel 1=low 2=low` (each fan's own
  level), `@fanauto devios|board` (who runs them on auto when it is not the BIOS), `@gpu SRC TEMP MEM RPM/RPM WHO` and
  `@gpuname NAME`; also `@temps CPU CORE...` (m°C: the CPU figure, -1 none, then each core's, up to 32), `@fanrpm N=RPM ...`
  (the hwmon numbers, -1 no reading), `@fanname N NAME`, `@cpuw MILLIWATTS` (the package's power from RAPL: Intel from Sandy
  Bridge, AMD Zen; `sensors_cpu.c`) and `@cpufacts CORES THREADS BASE_MHZ` (0: not known); the tooltip has "CPU power  23.4 W".
- **The levels** are dv-power's: it writes `level off|low|high|bios MODE HOT` to `/proc/sensors` every 2 s, and the add-on
  sets that level on its chip. `sensors fan MODE` and the taskbar become events for dv-power.

### Dell (SMM)

An SMI on port 0xB2, always from CPU 0, tried only on a Dell (a PCI function with subsystem vendor 0x1028) that answers
Dell's signature. As Linux's dell-smm-hwmon:

- A fan is one the status call (0x00A3) or the speed call (0x02A3) answers for. Speeds are raw × 30 unless the nominal speed
  or the readings show the BIOS reports real rpm.
- A call fails when eax comes back unchanged or 0xFFFF, and also when the carry flag is set (for readings that is only
  counted). Fan and sensor types (0x03A3, 0x11A3) are asked three times at the start and once more 10 s later; they are not
  asked on the models where Linux does not ask them.
- A fan without a type is named by its place: fan 1 "Processor Fan", fan 2 on a desktop "Motherboard Fan"; it still counts
  as a processor fan. A sensor without a type is "Dell sensor N (no type)".
- "Set fan" (0x01A3) with low or high. A fan whose status answers is set when its status differs; one known only by its speed
  is set every 30 s. When the BIOS keeps setting the level back, the model's "disable BIOS fan control" call (0x34A3, else
  0x30A3) is tried once; its pair (0x35A3, 0x31A3) gives control back.
- The keyboard light (`lights`) goes through Dell's SMBIOS calling interface (class 4, select 11), as Linux's dell-laptop.

### Nuvoton NCT6791D to NCT6799D

`../kernel/addons/power/sensors_nct.c`; the registers as Linux's nct6775 drives these chips. Only the ids Linux drives with these
registers go on (0xC800, 0xC910, 0xD120, 0xD350, 0xD420, 0xD450, 0xD428, 0xD800, masked 0xFFF8).

| Register (bank:index) | What it is | DeviOS |
|---|---|---|
| Super I/O 0x1A-0x1D, 0x2A, 0x2B, 0x2D, 0x2F, 0xE6; device 0x12's 0xE0, 0xEB, 0xED | which fan inputs and outputs the pins give | read; an output the pins do not give is never written |
| 4:0xC0-0xCB, 4:0xCE | fans 1-6, fan 7 (NCT6796D and later), in rpm | read |
| 4:0x90-0x96 | SYSTIN, CPUTIN, AUXTIN0-4 | read; shown when 1 to 114 °C |
| n:0x00 bits 4:0 | the temperature source output n follows | read |
| n:0x02 | the mode (0 manual, 1 Thermal Cruise, 2 Speed Cruise, 4 SmartFan IV) | high: manual; back as saved |
| n:0x09 | the duty in manual mode | high: 255 (or the learned fastest duty); back as saved |
| n:0x21-0x24 / 0x27-0x2A | the four SmartFan IV points: temperatures / duties | temperatures read only; low lowers the duties of points 1-3 to 60 % of the board's, never under the fan's floor |
| n:0x35-0x37 | the critical temperature and its duty | read only |

Outputs 1 to 7 are banks 1, 2, 3, 8, 9, A, B; output n drives fan input n. The names are the chip's inputs: fan1 "System
Fan", fan2 "CPU Fan", fan3 to fan7 "Aux Fan 0" to "Aux Fan 4". Which board header each is, is the board maker's wiring, and
DeviOS does not guess it. An output the board runs in another mode than SmartFan IV keeps the board's settings at low.

### ITE IT8721F and IT8728F

`../kernel/addons/power/sensors_ite.c`; the registers as Linux's it87 drives these chips.

| Register | What it is | DeviOS |
|---|---|---|
| 0x13 bits 0-2 | output n in PWM mode, else on/off | read; only PWM outputs are taken |
| 0x14 bit 7 | the outputs' polarity | read; active low: read only |
| global 0x27 bit 6, 0x29 bit 1 | PWM3 / PWM2 pins used as GPIOs | read; such an output is never taken |
| 0x15-0x17 | output n's control: bit 7 automatic, bits 0-1 its temperature | bit 7 cleared to take it, the saved byte back to give it back |
| 0x63 / 0x6B / 0x73 | the duty | low 102 (40 %), high 255, never under 77 (30 %); the saved byte back |
| 0x60-0x65 (+8 per output) | the board's curve | read only |

An output is taken when it is in PWM mode, automatic, active high, and its fan turns at the start. Taking writes the control
first, then the duty; giving back the duty, then the control. Fans that do not follow a change to or from high within 20 s
are given back.

### ASUS laptops

`../kernel/addons/power/sensors_asus.c`. The fan speeds come from the embedded controller's I/O window, whose ports the DSDT
names.

**The default: the full-speed switch.** On the ROG Strix G16 (G614) a custom curve moves the power limits: the firmware's DEVS for the
curves sets ASUS's Manual mode and raises the processor's limit and the NVIDIA card's Dynamic Boost targets, and DeviOS changes no power
limit. Its curves' mailbox also never answered here. So DeviOS does what Linux's asus-wmi does for `pwm1_enable` on these models
(FAN_TYPE_SPEC83):

| What | The firmware | DeviOS |
|---|---|---|
| switch | DEVS 0x00110013 (CPU), 0x00110014 (GPU), 0x00110031 (middle), argument 1 or 0: a command to the controller through ports 0x6C/0x68, its waits bounded | max: 1 on every fan; auto, a failure, unload, shutdown: 0 |
| state | DSTS of the same ids: the speed / 100, bit 19 while the switch is on (the middle fan has no bit) | a start that finds a bit on, or a switch left on in `/var/lib/devios/asusfans.state`, turns every switch off |

- Offered: modes auto and max (`@fanmodes auto max`, `@fanlevels high`); quiet, normal and manual are refused with "only max and auto on this
  model", and the controller keeps its curves.
- Each switch's DEVS is run dry at the start (writes kept, not done). Max that moves no slow fan within 20 s, or a fan at 0 rpm for 6 s: every
  switch off, the level held.
- `dmesg | grep 'ASUS fans'` says what was found; `sensors fan max` brings the three fans well up within half a minute, `sensors fan auto` back.

**The custom curves** (only with `sensors.asuscurves=1`) go through ASUS's WMI method `WMNB` (device `PNP0C14`), run in the AML interpreter ([acpi-aml](acpi-aml.md))
compiled into the add-on with EmbeddedControl regions:

- DSTS 0x00110024 (CPU), 0x00110025 (GPU) and 0x00110032 (middle fan), with the mode as argument, give the firmware's
  curves: 8 temperatures and 8 duties each, for all three modes, read at the start.
- DSTS 0x00120075, the throttle policy, is read only to know which mode's curve is in effect. It is never set: it moves the
  power limits.
- DEVS with the same ids writes a curve. Every curve DeviOS writes runs 100 % from 80 °C and keeps the firmware's
  temperatures.
- Control is offered only when DSTS gives a sane curve and each fan's DEVS passes a dry run at the start (the method run with
  its writes kept in a journal, not done). A level that does not take, a fan at 0 rpm for 6 s while its curve gives 30 % or
  more, or high that moves no fan within 20 s: back to the firmware's curves.

### Graphics cards

`../kernel/addons/power/sensors_gpu.c` asks each graphics driver for figures it already has, through `../kernel/gpuheat.h`;
neither driver needs the other, and nothing is written to a card.

- **NVIDIA:** the NVIDIA add-on opens, from the kernel's side, the page of figures NVIDIA's driver core shares with programs
  (`RM_USER_SHARED_DATA`), with its thermal and fan groups; the card's firmware renews it every 250 ms. A cooler counts once it
  has turned since the card started; the desktop cards stop their fans while cool. `/proc/driver/nvidia/devios` has a line
  `heat gpu 45 memory 52 C, fans 1350 1360 rpm`.
- **Radeon Vega (Raven):** `amdgpu.ko` reads THM_TCON_CUR_TMP, as Linux's amdgpu does. It is the same figure as the processor's
  Tctl.
- **Why the cards' fans are not set:** the NVIDIA driver core's requests for fan duty and fan control are not described in
  NVIDIA's open source, and a guessed request could set a fan wrong. So DeviOS only reads them; above its own limit a card
  throttles and runs its fans itself.

## Limits

- Only the families above. Other Super I/O chips (Fintek, other ITE and Nuvoton models) and other laptop makers' controllers
  are not read.
- The fan speeds an ACPI embedded controller keeps in its own memory are read only on ASUS laptops.
- Laptops' and boards' fan headers are named by the chip's inputs, not by the board's printing.
- The control parts for the Super I/O chips and ASUS laptops are new and have run on very few computers. If something
  sounds wrong, `sensors fan auto` gives everything back, and the settings above switch control off.
- No fan control for graphics cards.
