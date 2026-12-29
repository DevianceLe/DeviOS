# ACPI AML before power-off, and wake-on-LAN

Before DeviOS switches a computer off it does what Linux does: it runs the firmware's own `_TTS(5)` and `_PTS(5)` methods,
prepares the network cards that may wake the computer, and then picks the order in which it asks the chipset and the
firmware to cut the power. For that `acpi.ko` has a small AML interpreter of its own. This page is for you if a computer
does not wake from DeviOS by a magic packet, does not switch off, or if you want to use the interpreter elsewhere.

It has run on a few desktops and laptops. On most of them nothing changes; it matters on boards whose firmware arms the
wake of a network card only in its own sleep code.

## Using it

There is nothing to switch on. Wake-on-LAN by magic packet is armed at every power-off on the cards whose drivers know how
(see [hardware](hardware.md)). The computer's own setup (BIOS or UEFI settings) must allow waking from the network.

In `/etc/devios/cmdline`:

| Setting | What it does |
|---|---|
| `power.aml=0` | runs no AML at all, neither at the start nor at the power-off; the order of the two tries stays as below |
| `power.s5smi=bios` | the firmware's sleep handler first, the chipset alone second |
| `power.s5smi=chipset` | the chipset alone first, the firmware's sleep handler second |

If a computer hangs at power-off (the screen black, the fans still on), hold the power button and try
`power.s5smi=chipset`. If it does not wake by a magic packet, try `power.s5smi=bios`, and check the setup's wake and deep
sleep settings.

### What the log says

At every start a read-only check runs over the same tables and says what the power-off will do:

```
power: AML boot check: 8 tables, 5651 objects, 1472 KB, 12 ms; power-off will run _PTS(5); 05:00.0 \_SB_.PCI0.RP09.PXSX: _PRW GPE 69 to S4 (not for S5, as Linux); BIOS's sleep handler first (Dell firmware, a network card in a slot)
```

At the power-off, just before the network cards are armed:

```
power: AML: 8 tables, 5651 objects; 05:00.0 \_SB_.PCI0.RP09.PXSX: _PRW GPE 69 to S4 (not for S5, as Linux); _TTS(5) none, _PTS(5) run (257 opcodes; ...), _SST none; wake GPEs kept from _PRW: none (9 ms)
power: ACPI S5: ... (try 1 the BIOS's sleep handler, try 2 the chipset alone, then a restart; Dell firmware, a network card in a slot)
```

`_PTS(5) not run: <why>` means the checker found a branch it could not do, so nothing of it ran. `_PTS(5) STOPPED: <why>`
means it stopped while running (an access outside a region, a loop that did not end). Either way the power-off goes on.

## How it works

### The power-off, step by step

`pw_off` in `../kernel/addons/power/power.c`, with `../kernel/addons/power/s5prep.c`:

1. ACPI mode (SCI_EN).
2. The DSDT and every SSDT of the XSDT (else the RSDT) are loaded into a namespace (`aml.c`).
3. `\_TTS(5)`, if there is one.
4. Each Ethernet card that can wake (class 02/00, PME from D3) is found in the namespace by its PCI address (the root
   bridge's `_BBN`, `_ADR`, the bridges' bus numbers), with its `_PRW`, or its bridges' when it has none (as Linux's
   `acpi_pci_propagate_wakeup`). A `_PRW` that wakes from S5 gets its power resources switched on, `_DSW(1, 5, 3)` or
   `_PSW(1)`, and its GPE stays on through S5.
5. `\_PTS(5)`, then `\_SI._SST(0)` if there is one.
6. One log line, then the network cards are armed for wake-on-LAN (`net_arm_wol`). Linux runs `_PTS` after the drivers'
   shutdown; DeviOS runs it before arming the cards, so that the network still works while it logs. No board's `_PTS` seen
   so far touches a network card or its port.
7. All GPEs off and their status cleared, then the kept ones on again: a `_PRW`'s for S5, and the GPE of the chipset's own
   Intel network port (GPE 0x6D) when its driver armed it.
8. SLP_TYP and SLP_EN, in two tries (below).
9. If the computer still runs after both tries, it restarts instead of hanging.

Steps 3 to 5 each run only when `aml_check` passes the method first: a walk over every branch of it and of every method it
calls, without running anything. It fails when any branch could reach a region DeviOS does not serve (an embedded
controller, CMOS, SMBus, a GPIO or serial-bus field), `Load` or `Fatal`, or an opcode the interpreter lacks. All or nothing:
a `_PTS` never stops half done. A computer whose `_PTS` fails the check powers off as it did without AML.

### Two tries, and which comes first

On Intel chipsets, writing SLP_EN calls the firmware's sleep SMI handler when SLP_SMI_EN is set, which the boards' `_PTS`
usually does. Under Linux and Windows that handler always runs. DeviOS tries both ways: the chipset alone (SLP_SMI_EN
cleared) and the firmware's handler (SLP_SMI_EN set).

- **The firmware's handler first** on an Intel chipset with Dell firmware (the FADT's OEM ID is `DELL`) **and** an Ethernet
  card that can wake behind a PCIe bridge (in a slot, or a chip of its own; not the chipset's port on bus 0). On such
  boards every `_PRW` stops at S4, so neither Linux nor DeviOS keeps a GPE for S5; the firmware's sleep code is the only
  thing left that arms the slot's wake.
- **The chipset alone first** everywhere else. Some boards' handlers hang (seen on an ASRock board with AMI firmware), and
  the chipset alone switches them off.
- AMD has no SLP_SMI_EN: one try.
- `power.s5smi=` decides instead.

### Wake-on-LAN

From S5 the PCIe link is down and a card wakes the computer through its WAKE# line, which the chipset reports as
PCIEXP_WAKE_STS in PM1, not as a GPE. That works as long as PCIEXP_WAKE_DIS in PM1_EN is 0. The drivers arm the card itself
in `net_arm_wol` (`../kernel/addons/net/net_if.c` calls each driver's `wol`): magic packet only. The chipset's own Intel port
(I219) wakes through the PME_B0 event, GPE 0x6D, which step 7 keeps on when its driver armed it.

### The interpreter

`../kernel/addons/power/aml.c` and `aml.h`: our own C in DeviOS's dialect, with no kernel function inside; everything it needs
from the machine comes through `struct aml_io`. The same file is compiled into `acpi.ko`, into `i2c-hid` (finding touchpads,
[i2c-touchpad](i2c-touchpad.md)) and into `sensors.ko` (ASUS laptops' fans, [fans](fans.md)), each with its own namespace.

It runs AML straight from the table bytes. Loading runs the tables' top level: Scope, Device, Method (bodies only
remembered), Name, OperationRegion (its address read at first use, as ACPICA does), Field, IndexField, BankField, and If/Else
at the top level. A method is parsed as it runs, so a call knows its argument count from the namespace, and branches not
taken are skipped by their length.

**It has:** integers (32 bits for a DSDT before revision 2), strings, buffers, packages, references (RefOf, Index, DerefOf,
CondRefOf), locals and arguments, If/Else/While/Break/Continue/Return, Store and CopyObject with ACPI's conversions, the
arithmetic, logic and conversion operators, Concatenate, Mid, Match, SizeOf, ObjectType, buffer fields, fields in
SystemMemory, SystemIO and PCI_Config regions (every access type and update rule; AnyAcc as bytes, and the slack at a
region's end as ACPICA allows), index and bank fields, methods with arguments, objects a method makes (gone when it
returns), and `\_OSI` answered as Linux answers. Mutexes, events and Notify do nothing. EmbeddedControl regions only where
the user of the file switches them on (`AML_WITH_EC`, `aml_set_ec`).

**It stops an evaluation** (logged once; the rest goes on) at an unknown opcode, Load or LoadTable, Fatal, another region
space, an access outside a region, a name that does not exist, more than 2,000,000 opcodes or 5 s of Sleep, 16 nested calls,
48 nested expressions (about 30 KB of stack), or 12 MB of memory. A table part that does not load (an SSDT that names
objects its DSDT lacks) is skipped alone. The legacy ports Linux keeps AML away from (PIC, PIT, RTC, CMOS, DMA, port 0x92,
ELCR, 0xCF8) are dropped the same way. `_INI` and `_REG` are not run at the power-off.

**Probe mode** (`aml_set_probe`): every write and every port read is refused, and memory is read only below the PCI
windows. The boot check and `i2c-hid` use it.

### Files

| File | What it is |
|---|---|
| `../kernel/addons/power/aml.h` | the interpreter's interface: `aml_open`, `aml_load`, `aml_call`, `aml_check`, `aml_prw`, `aml_pci_node`, `aml_set_probe` |
| `../kernel/addons/power/aml.c` | the interpreter |
| `../kernel/addons/power/s5prep.c` | what Linux does before S5: `_TTS`, the cards' `_PRW`, `_PTS`, `_SST`; the order of the tries; the boot check |
| `../kernel/addons/power/power.c` | the power-off itself, the two tries, the restart when the computer stays on |
| `../tools/amldump.py` | reads AML tables on a PC without iasl: `python3 tools/amldump.py DSDT.aml SSDT1.aml --find _PTS` prints an object as ASL-like text |

## Limits

- Whether a board wakes from S5 by magic packet still depends on its firmware and its setup. When the firmware's sleep
  code does the arming, DeviOS can only make sure that code runs.
- The firmware's SMI code cannot be read (SMRAM is locked), so the order of the tries is chosen by the firmware's maker and
  by where the card sits, not by what the code does.
- If the firmware's handler hangs on a board where it goes first, the second try never comes: hold the power button, then
  set `power.s5smi=chipset`.
- No sleep (S3) or hibernation; only switching off.
