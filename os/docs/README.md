# Technical documents

For people who want to change DeviOS. [The readme](../README.md) says how to build and start it.

| Document | What it is about |
|---|---|
| [small-core.md](small-core.md) | **Read this first**: what the kernel's core keeps, the add-ons and their hooks, how a live patch is made |
| [kernel-conventions.md](kernel-conventions.md) | Rules for code; the command lines of the compiler, assembler and linker |
| [c-dialect.md](c-dialect.md) | The C that DeviOS's own compiler takes |
| [cxx.md](cxx.md) | How its C++ works |
| [packages.md](packages.md) | What a package is and how to describe one |
| [update-contract.md](update-contract.md) | **Your own update feed**: keys, files, what the updater does |
| [core-slots.md](core-slots.md) | Two kernels on a drive, and the one try of a new one |
| [recovery.md](recovery.md) | The Recovery screen |
| [session.md](session.md) | How an open app is replaced by a newer version |
| [devibuilder.md](devibuilder.md) | **DeviBuilder for its users**, with pictures: making an app, what needs a click, Full mode, connecting a language model |
| [fence.md](fence.md) | What an app that nobody has read may do |
| [actions.md](actions.md), [appkit.md](appkit.md), [keeper.md](keeper.md), [self-kit.md](self-kit.md) | DeviBuilder: administrative actions, building apps, its two halves, changing DeviOS itself |
| [kvm.md](kvm.md), [virtual-machines.md](virtual-machines.md) | Virtual machines |
| [nvme-root.md](nvme-root.md) | **DeviOS on an NVMe drive**: installing, a partition's place, the way back |
| [shared-drive.md](shared-drive.md) | **DeviOS beside another system** on one drive |
| [nvme.md](nvme.md) | NVMe drives: the driver |
| [intel-driver.md](intel-driver.md) | Intel graphics |
| [gfxaccel.md](gfxaccel.md) | The desktop's copies on the graphics chip |
| [sound-control.md](sound-control.md), [sound-capture.md](sound-capture.md) | Volumes, recording |
| [machine-color.md](machine-color.md) | A colour of its own for each computer |

The compiler has [a readme of its own](../compiler/README.md), and so has [the start on UEFI computers](../boot/efi/README.md). Most source files say at their top how they work.
