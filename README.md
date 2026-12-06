# rice

A minimal C11 utility for dotfiles, file installation, and standalone Linux binaries.

Rice uses a bare Git repository to manage dotfiles directly from `$HOME`, without symlinks or a working-tree clone.

## Features

- Bare Git dotfile management
- Install files, directories, and archives from local paths or URLs
- GitHub release binary and AppImage installation
- SHA-256 tracking and conflict detection
- Single C11 binary with minimal dependencies

## Installation

### Prebuilt

Download and inspect:

```sh
curl -fsSLO https://raw.githubusercontent.com/h-jangra/rice/master/install.sh
less install.sh
sh install.sh
```

Or install directly:
```sh
curl -fsSL https://raw.githubusercontent.com/h-jangra/rice/master/install.sh | sh
```
Installs to `~/.local` by default.

### From source

Requirements: Clang, Make, Git.
```sh
git clone https://github.com/h-jangra/rice.git && cd rice
make install
```

For system-wide installation:
```sh
sudo make install PREFIX=/usr/local
```

Uninstall with `make uninstall` or `sudo make uninstall PREFIX=/usr/local`, respectively.

## Usage

**Dotfiles**
```sh
rice init username/dotfiles
rice add ~/.bashrc ~/.config/nvim
rice status
rice diff
rice discard ~/.bashrc
rice push
```

**Restore**

```sh
rice init username/dotfiles
rice restore
```

**Install files**

```sh
rice install ./config ~/.config
rice install https://github.com/user/repo/tree/main/browser
rice install https://example.com/package.zip ~/.local/share/package
rice install -e https://example.com/fonts.zip
```

**Binaries**

```sh
rice bin owner/repository
rice bin owner/repository --tag v1.0.0
rice bin list
rice bin remove repository
```

## Documentation

```sh
rice help
rice help <command>
man rice
```

Bash, Zsh, and Fish completions are included.

## Dependencies

**Build:** ```clang make git curl tar unzip zstd coreutils```

**Runtime:** Git, curl, tar, unzip, zstd, sha256sum.

## License

[MIT](LICENSE)
