# Disk Usage

Disk Usage shows what takes the room on a drive, folder by folder, the largest first, the way `ncdu` does in a terminal, but
in a window. This document is for people who use it and for those who want to change it.

**Start > System > Disk Usage** (`dv-diskuse`, package `app-diskuse`, installed by default). It is a program of DeviOS
itself, not a DeviBuilder app, because it has to read the whole drive.

## Using it

It starts walking the whole drive (`/`) at once. The list at the top picks another place: your home folder, each drive
mounted under `/media` (with its free room), or any folder ("Another folder...").

| In the window | What it does |
|---|---|
| a row | a folder or file of the folder shown: its size, its share of that folder (with a bar), how many items it holds |
| <kbd>Enter</kbd>, <kbd>Right</kbd>, a double click | into that folder |
| <kbd>Backspace</kbd>, <kbd>Left</kbd>, <kbd>Up</kbd> | up one folder (not above the place that was walked) |
| Largest first / By name / Most items first | the order of the rows |
| Show in Files (also on the right-click menu, with Copy path) | the folder, or a file's folder, in Files |
| Stop, Scan again, <kbd>F5</kbd> | stops the walk (what it found so far stays), or walks the same place again |
| Move to Trash (also <kbd>Delete</kbd> and the right-click menu) | after asking, the selected row goes to Files' Trash, as Files' "Move to trash" does |
| Delete for good, Empty the Trash | what the same button says for a row inside the Trash, for the Trash's own row, and on a drive that has no Trash: after asking, gone for good |

You can look through the folders while the walk is still going; the window refreshes twice a second.

Moving something to the Trash frees no room yet: the totals stay, and the row shows up under the Trash's row (when the walk
covered the Trash). The room comes free when the Trash is emptied: select the `.trash` row in the home folder and press
Empty the Trash, or empty it in Files.

```bash
dv-diskuse [FOLDER] [--trash DIR]
```

walks FOLDER at the start instead of `/`. `--trash DIR` uses another folder as the Trash, so that tests never touch the
real one.

## How it works

The source is one file, [`user/diskuse/diskuse.c`](../user/diskuse/diskuse.c).

- **The walk.** A worker thread (`ui_task_spawn`) walks the place depth first with `vfs_open`, `vfs_readdir` and
  `vfs_lstat`. Every file and folder becomes a node in memory, in an arena of 1 MiB pieces that only the worker adds to
  and that is freed before the next walk (about 80 bytes an item). A `dv_mutex` guards the links and sizes; the worker
  adds each item's size to every folder above it as it goes, which is why the window can be browsed during the walk.
- **Sizes** are the room on the drive (`st_blocks * 512`, as `du` counts), or the file size on a file system without
  blocks. A file with several names (hard links) counts once. Symbolic links are not followed.
- **One drive.** The walk stays on the place's drive: a folder where another drive is mounted (`/proc`, `/dev`, `/tmp`,
  `/media/...`) is a row marked "other drive" and is not counted. Pick that drive to walk it.
- **Progress.** When the place is the top of a drive, the bar is the share of the drive's used room (from `statfs`) counted
  so far; for a folder it only moves. Folders deeper than 96 levels are counted as items but not walked.
- **Trash and delete.** Move to Trash is a rename into Files' Trash (`name.2`, `name.3` ... when the name is taken there).
  Deleting for good runs on a thread of its own, depth first, and never goes into another drive mounted inside the folder.
  Neither runs during a walk, and a walk does not start during a delete; the window waits to close until a delete is done.
  Afterwards the tree is mended in place (sizes taken off every folder above; put on the Trash's row when the item went
  there). When a delete stops half way, the status line says so and asks for Scan again.
- **Refused, with the reason:** the folder that was walked itself; a folder another drive is mounted on; DeviOS's own
  folders (`/bin`, `/boot`, `/compiler`, `/dev`, `/devios`, `/etc`, `/firmware`, `/lib`, `/lib64`, `/proc`, `/run`,
  `/sbin`, `/sys`, `/usr`, `/var`, `/opt/nvidia` and everything in them); anything at the top of the drive (`/home`,
  `/opt`, `/swapfile` ...); a home or drive folder (`/home/X`, `/media/X`, `/shared/X`); the swap file or a folder that
  holds it.
- **Privacy.** The questions say "the selected folder" or "the selected file" with its size and items, never its name,
  because a dialog's text goes to the log. The log has `diskuse: scan started` and
  `diskuse: scan done N items, N errors in N ms`, never a file or folder name.

## Limits

- Speed is the file system's: a walk counts a few thousand items a second, about what `du` does on the same drive. A drive
  with millions of files takes many minutes. The Linux layer's `stat` looks every path up from `/`, so a walk relative to
  the open folder would not be faster.
- The Trash is Files' Trash, `/home/user/.trash`, whichever account is signed in.
- Memory grows with the number of items (about 80 MB for a million).
