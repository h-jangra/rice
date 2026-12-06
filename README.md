# Rice

A minimal, native C11 CLI for managing dotfiles, installing files and directories, and managing standalone Linux binaries.

Rice uses a bare Git repository to manage dotfiles without symlinks or a working-tree clone.

## Features

- **Bare Git repository** — Manage dotfiles directly from `$HOME`.
- **No symlinks** — Files remain in their original locations.
- **Selective installation** — Install individual files, directories, or repository subdirectories.
- **Git integration** — Commit, push, pull, restore, and manage branches.
- **Remote sources** — Install from GitHub, GitLab, Codeberg, direct URLs, and local paths.
- **Archive support** — Extract ZIP, TAR, and compressed archives safely.
- **Binary installation** — Install Linux binaries and AppImages from GitHub releases.
- **Binary tracking** — Record installed binaries with SHA-256 checksums and restore them later.
- **Safe operations** — Conflict detection, backups, atomic file replacement, and protected removal.
- **Native implementation** — Written in C11 with minimal external dependencies.

## Installation

### Prebuilt binary

```bash
sudo curl -fL https://github.com/h-jangra/rice/releases/latest/download/rice-x86_64-linux -o /usr/local/bin/rice
sudo chmod +x /usr/local/bin/rice
```

### Build from source

Requirements: Clang, Make, and Git.

```bash
git clone https://github.com/h-jangra/rice.git
cd rice
make
sudo make install
```

Uninstall:

```bash
sudo make uninstall
```

## Quick Start

### Dotfiles

Initialize Rice with an existing remote repository:

```bash
rice init username/dotfiles
```

Or provide a full URL:

```bash
rice init https://github.com/username/dotfiles.git
```

Rice initializes a bare Git repository at `~/.rice`, configures the remote, and fetches repository metadata without checking out files into your home directory.

Track your dotfiles:

```bash
rice add ~/.config/nvim ~/.zshrc ~/.gitconfig
```

Commit and push:

```bash
rice push
```

Check tracked files and changes:

```bash
rice list
rice status
rice diff
```

Update from the remote:

```bash
rice pull
```

Restore dotfiles on another machine:

```bash
rice init username/dotfiles
rice restore
```

Rice preserves existing files through conflict detection and backups during restoration.

### Install Files and Directories

Install from a local path:

```bash
rice install ./config ~/.config
```

Install a GitHub file:

```bash
rice install https://github.com/username/dotfiles/blob/main/.zshrc ~/.zshrc
```

Install a GitHub directory:

```bash
rice install https://github.com/username/dotfiles/tree/main/wallpapers ~/Pictures/wallpapers
```

Install directory contents directly into a destination:

```bash
rice install https://github.com/username/dotfiles/tree/main/wallpapers ~/Pictures
```

Install directly from a URL:

```bash
rice install https://example.com/config.tar.gz
```

Install an archive into a specified destination:

```bash
rice install https://example.com/package.zip ~/.local/share/package
```

Interactively select files and edit destinations before installing:

```bash
rice install -e https://example.com/fonts.zip
rice i --edit ./local-config
```

This opens a temporary `source : destination` manifest in `$VISUAL` (falling back to `$EDITOR`). Remove lines to skip files, edit destinations to redirect them (`$` expands to the original filename), then confirm the summary to install.

Batch installation from stdin:

```bash
printf '%s\n' \
  'https://example.com/config.tar.gz' \
  './local-config' | rice install
```

### Binaries

Install a binary from GitHub releases:

```bash
rice bin sharkdp/bat
```

Select a specific release:

```bash
rice bin starship/starship --tag v1.18.0
```

List and remove managed binaries:

```bash
rice bin list
rice bin remove bat
```

## Commands

| Command | Alias | Description |
|---|---|---|
| `init [remote]` | | Initialize the bare repository |
| `add <path...>` | `a` | Track files and directories |
| `remove <path>` | `rm` | Untrack a path |
| `list` | `ls` | List tracked dotfiles |
| `status` | `st` | Show repository status |
| `diff [path]` | `d` | Show changes |
| `push` | `p` | Commit and push to origin |
| `pull [-f]` | `pl` | Pull remote changes |
| `switch [-c] <branch>` | `sw` | Switch or create a branch |
| `branches [-a]` | `br` | List branches |
| `restore` | `rs` | Restore tracked dotfiles |
| `discard [path] [-f]` | `dis` | Discard local changes |
| `install <source> [dst]` | `i` | Install files and directories |
| `bin <subcommand/source>` | | Install and manage binaries |
| `doctor` | | Check dependencies and repository health |
| `help [command]` | | Show help |
| `version` | | Show version |

## Dependencies

Build dependencies:

- Clang
- Make

Runtime utilities:

- Git
- curl
- tar
- unzip
- zstd
- sha256sum

## License

MIT
