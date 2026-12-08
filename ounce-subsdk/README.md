# exlaunch-ounce
A framework for injecting C/C++ code into Nintendo Switch applications/applet/sysmodules.

This fork runs exlaunch modules in Switch 2 games under [kaiHEN](https://github.com/ouncebrew/kaihen).
Upstream exlaunch is [shadowninja108/exlaunch](https://github.com/shadowninja108/exlaunch); report problems
with this fork here, not upstream.

> [!NOTE]
> This project is a work in progress.

## Switch 2

A module is a game's `subsdk9`, loaded by kaiHEN's LayeredFS from
`sdmc:/kaihen/contents/<program ID>/exefs/subsdk9`. The program ID is the one the game runs with on Switch 2,
which starts with `04`, with its last three digits set to `000` (kaiHEN's `sdmc:/kaihen/layeredfs/status.txt`
names the folder after the game's first launch). Only `LOAD_KIND := Module` is supported.

Requirements:

- kaiHEN 20261201 or later on the console.
- The Switch 2 devkit: libounce for the build rules and CPU flags, and the libkaihen package for RO's client
  functions (`dkp-pacman -S libounce libkaihen` with the `[ounce]` repository).

Set `PROGRAM_ID` in `config.mk`, then `make`. `make deploy-ftp` uploads to kaiHEN's FTP plugin (port 5000).
Only `subsdk9` is needed: LayeredFS ignores the `main.npdm` that is uploaded with it, because its ACID and
ACI0 are not the game's.

What differs from upstream:

- **Code writes.** A Switch 2 game's kernel capabilities do not allow `svcMapProcessMemory`, so the module
  cannot map its own code writable. Patches and hooks are made in copies, and kaiHEN's RO writes the changed
  bytes (`KaihenRoCommand_WriteCode`, `source/lib/kaihen/code_write.c`). RO first checks that the code still
  holds the bytes the copy started from. `util::RwPages` is that copy; the patchers keep a few pages of the
  main module at a time (`setting::PatchPageCount`).
- **The module exports nothing** (`misc/module.ver`). rtld looks symbols up across the game's modules in load
  order, and `subsdk9` loads before `sdk`.
- **No marker after the MOD0 offset.** Switch 2 does not load a module with upstream's `~~exlaunch uwu~~`
  string at offset 0x10 of its text.

# Credit
- Atmosphère: A great reference and guide.
- oss-rtld: Included for (pending) interop with rtld in applications (License [here](https://github.com/shadowninja108/exlaunch/blob/main/source/lib/reloc/rtld/LICENSE.txt)).
- [shadowninja108/exlaunch](https://github.com/shadowninja108/exlaunch): the framework this fork is.
