# disktree

**English** · [Русский](README.ru.md) · [Українська](README.uk.md)

See what takes up your disk, right in the terminal. Inspired by WizTree, made for Linux, and aware of btrfs snapshots.

![Folder list on the left, a map of the disk on the right](assets/folders.png)

## What it does

- **Map of the disk.** Every block is a file or a folder, and its area is its size. Folders are labeled right on the map, colors show the type of file.
- **Large files.** The 1000 biggest files in one list, wherever they are.
- **Clean up.** Pacman cache, Flatpak, app caches, trash, logs, Docker and old `node_modules`, each with its size and the command that frees the space.
- **Btrfs snapshots.** An old snapshot can hold gigabytes that other tools don't show, or count twice. disktree keeps snapshots out of the total and measures how much space each one holds on its own.
- **Plain words.** Pick a well-known folder and disktree says what it is and whether to leave it alone.
- **Fast.** It scans in parallel: 1.5 million files took 2 to 6 seconds on an NVMe drive.
- **Read-only.** disktree never deletes anything. It shows, you decide.

![The largest files, with the selected one lit up on the map](assets/files.png)

## Install

You need Linux, a C++20 compiler, `make` and ncurses.

| System | Packages |
|---|---|
| Arch, CachyOS, Manjaro | `sudo pacman -S --needed base-devel git ncurses` |
| Debian, Ubuntu | `sudo apt install build-essential git libncurses-dev` |
| Fedora | `sudo dnf install gcc-c++ make git ncurses-devel` |

```bash
git clone https://github.com/qwerxd100/disktree.git
cd disktree
make install
```

This puts `disktree` into `~/.local/bin`. If the shell can't find it, add that folder to your `PATH`. To remove it, delete `~/.local/bin/disktree`.

## Use

```bash
disktree            # the whole system
disktree ~/Videos   # one folder
```

Some system folders and snapshots are only readable by root:

```bash
sudo ~/.local/bin/disktree
```

| Key | Mouse | Action |
|---|---|---|
| `↑` `↓`, `PgUp` `PgDn` | click, wheel | select |
| `→` or `Enter` | click the selected item | open the folder or file; in the other tabs, show where it is |
| `←` or `Backspace` | right click | go back |
| `1` `2` `3`, `Tab` | click a tab | switch tabs |
| `s` | | measure snapshots |
| `q` | | quit |

While disktree is open, hold `Shift` to select text with the mouse.

## Good to know

- Sizes are what files occupy before btrfs compression, so the real usage can be lower.
- Hard links are counted once. Other drives and network folders are skipped: run disktree on them separately.
- Measuring snapshots uses `btrfs filesystem du` and can take a few minutes. Space shared by several snapshots is not included in any of them.
- Ext4, XFS and other filesystems work too, just without the snapshot part.

## Development

It is one C++ file, [disktree.cpp](disktree.cpp). Run the tests with `make test`.

## License

[MIT](LICENSE)
