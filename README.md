<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="https://github.com/bear-language/bear-vscode/blob/main/images/bear-logo-text-dark.png?raw=true">
    <source media="(prefers-color-scheme: light)" srcset="https://github.com/bear-language/bear-vscode/blob/main/images/bear-logo-text-light.png?raw=true">
    <img alt="The Bear Programming Language"
         src="https://raw.githubusercontent.com/zachMahan64/bear-vscode/refs/heads/main/images/bear-logo.png"
         width="50%">
  </picture>

</div>

-------------
- A modern C-alternative with powerful static reflection, compile-time evaluation, and metaprogramming. 
- Bear is statically-typed and compiled using LLVM as the backend.

## Documentation
- [Grammar](docs/syntax.md)
- [References](docs/references.md)
- Language reference to come.
- Introductory website to come.

## Set up
#### Build
- See the [build docs](docs/build.md) for more detailed instructions, including how to build a custom LLVM distribution (if wanted) and building on Windows.
- You will need git, gcc or clang, and CMake installed.
- The build also works using MinGW on Windows (Msys2 ucrt64).
```bash
# installing LLVM development packages:

# Ubuntu / Debian
sudo apt install llvm-dev zlib1g-dev libzstd-dev

# Fedora / RHEL 
sudo dnf install llvm-devel llvm-static zlib-ng-compat-devel libzstd-devel

# Arch 
sudo pacman -S llvm

# macOS
brew install llvm # follow instructions after install to put this on your path

# next build bearc:
git clone https://github.com/bear-language/bear.git
cd bear
cmake -B build -S .
cmake --build build

# convient scripts for developers:
./scripts/clean-all.sh [Release|Debug] # builds bearc and libbearc
./scripts/clean.sh     [Release|Debug] # builds bearc
./scripts/tests.sh                     # build and run unit tests
./scripts/fuzz.py                      # run fuzz tests
```
- Also, you will probably want to put `/path/to/bear/build/bearc/` on your path.

#### Run
```
bearc --help          # to see CLI usage
```

#### Hello World 
```bear
import "std/print.br";

fn main() {
    std..println("Hello, World!");
}

```

#### Tooling 
- [A Neovim plugin is availible](https://github.com/bear-language/bear.nvim), which easily can be used in Vim as well.
- [A VSCode extension is availible](https://github.com/bear-language/bear-vscode), which includes syntax highlighting. Right now, local install is required, directions are in the linked repo.
- [A language server is availible](https://github.com/bear-language/bearls), which implements the LSP for use in any editor that supports it.
- More to come in the future

#### Standard Library
- See it [here](bear/std/).
