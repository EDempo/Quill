# Quill

Quill is a small terminal text editor written in C. It has no third-party
dependencies: terminal control is handled with `termios`, rendering is done
with ANSI escape sequences, and files are read and written with POSIX calls.

The project is a systems-programming exercise — a complete editor small enough
to read in one sitting. It demonstrates raw terminal input, an in-memory line
buffer, viewport scrolling, incremental search, and flicker-free screen
rendering without leaning on a UI toolkit.

## Features

- Open, edit, and save text files
- Normal and insert modes
- Arrow-key and `h` / `j` / `k` / `l` navigation
- Incremental search with match cycling
- Unsaved-changes guard on quit
- Status bar showing filename, line count, mode, and modified state
- Horizontal and vertical scrolling, with tabs expanded to 8 columns
- Sanitizer build for development

## Requirements

- A POSIX-compatible system (Linux, macOS, or a BSD)
- A C99 compiler (`cc`, `gcc`, or `clang`)
- `make`

## Build

```sh
make          # optimized build -> ./quill
make debug    # AddressSanitizer + UndefinedBehaviorSanitizer build
make clean    # remove the binary
```

## Usage

```sh
./quill            # start with an empty buffer
./quill notes.txt  # open an existing file, or create it on first save
```

`quill --help` prints usage; `quill --version` prints the version.

## Keybindings

`Ctrl-I` is the same byte as Tab, so Tab enters insert mode. Esc always
returns to normal mode.

| Key               | Mode   | Action                                       |
| ----------------- | ------ | -------------------------------------------- |
| `Tab` / `Ctrl-I`  | both   | Enter insert mode                            |
| `Esc` / `Ctrl-N`  | both   | Enter normal mode                            |
| `Ctrl-S`          | both   | Save (prompts for a name if unnamed)         |
| `Ctrl-Q`          | both   | Quit; press twice if there are unsaved edits |
| `Ctrl-F`          | both   | Search; arrows cycle matches, Enter accepts  |
| Arrow keys        | both   | Move the cursor                              |
| `h` `j` `k` `l`   | normal | Move left, down, up, right                   |
| `Enter`           | insert | Insert a new line                            |
| `Enter`           | normal | Move down one line                           |
| `Backspace`       | insert | Delete the previous character                |
| `Backspace`       | normal | Move left one character                      |
| Any printable key | insert | Insert the character                         |

## How it works

- **Rows.** Each `EditorRow` keeps the raw line from disk alongside a rendered
  version with tabs expanded. Editing updates the raw bytes, then rebuilds the
  rendered form so the display column and the file column stay in sync.
- **Append buffer.** A frame is composed in memory and flushed with a single
  `write()`. This avoids the flicker of many small terminal writes.
- **Viewport.** `editor_scroll` derives `row_off` / `col_off` from the cursor
  position, which keeps the caret visible during navigation and search.
- **Raw mode.** `enable_raw_mode` disables echo, line buffering, and signal
  keys, then registers `atexit(disable_raw_mode)` so the terminal is restored
  even when the program exits through an error path.
- **Single translation unit.** The editor is deliberately one `quill.c` file;
  the goal is readability, not a library boundary.

## Project layout

```text
quill.c          Editor implementation
Makefile         Build targets (all, run, debug, clean)
.clang-format    Formatting rules used by clang-format
.editorconfig    Editor defaults for contributors
```

## Acknowledgements

The architecture follows the line-based editor design popularised by
Salvatore Sanfilippo's [kilo](https://github.com/antirez/kilo) and the
accompanying "Build Your Own Text Editor" walkthrough.
