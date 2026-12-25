# Packages

DeviOS is made of packages: the core, each add-on, each program, each group of data. `pkg/*.pkg` describes them, one file each; `pkg/names.txt` lists every
name with its kind. The build writes a list of files for each (`user/build/`, step `packages` in `build.dv`), an update feed carries them
(`docs/update-contract.md`), and `dv-software` installs, updates and removes them (`lib/pkg/`).

## A description

    name     = app-terminal
    kind     = app
    summary  = Terminal: the Unix terminal, with a shell, tabs and the system's commands
    section  = Apps
    required = 1
    default  = 1
    depends  = core, data-etc, data-fonts
    app      = terminal
    files    = /usr/bin/dv-term=build/apps/dv-term ...

- **kind:** `core`, `module`, `program`, `app`, `data`, `lib` or `meta` (only `depends`).
- **required:** cannot be removed. **default:** a new system has it; the user may remove it, and an update does not bring it back.
- **files:** path on DeviOS = file of the build. `@deployer` in place of a file means that whoever publishes the feed adds it: a program that DeviOS does not
  build, such as Alpine Linux's (`pkg/alpine-*`, `tools/alpine/`). None of those programs are in this repository.
- A name that is not in `pkg/names.txt`, or a file in two packages, stops the build.

## On an installed system

- **Commands:** `pkg list [--installed|--available]`, `info`, `install`, `remove`, `update`, `rollback [NAME]`. The app Software does the same with windows.
- **Trust:** the one signature on `latest.json` -> each `packages[].manifest` SHA-256 -> each manifest file
  entry must equal the release's `files` entry (path, size, SHA-256); a file in two packages, or a package
  naming the release file, refuses the release.
- **Order of an update:** data and libraries, programs, add-ons, apps, the core. A package that fails is put back and marked bad; packages that depend on it
  are left as they were; the others go on.
- **How each kind goes in:** data and programs are replaced (a temporary file, then a rename); an add-on is replaced while it runs; an app restarts in place
  (`docs/session.md`); the core gets a live patch, or waits in the other slot for the next restart (`docs/core-slots.md`). Nothing restarts without being asked
  or announced.
- **Going back:** `/var/lib/dvpkg/previous/NAME/` keeps the version before each package's last change.
- **Files:** `/var/lib/dvpkg/`: `feed.json`, `state.json`, `installed/NAME.json`, `manifests/`, `previous/`.

## Alpine's packages

`apk` and the app Software also install programs from Alpine Linux's catalog (`/etc/apk/repositories`). Alpine signs them, and DeviOS checks that before it
installs anything.
