# SukiSU Nova source pin

- Project: https://github.com/SukiSU-Nova/SukiSU-Nova
- Release: v3.0.0
- Commit: c60f21b9e00e35e898f8d21e0612465b76b9beec
- Imported paths: `kernel/` and `uapi/` into this A5 driver directory
- Integration: built-in `CONFIG_KSU=y`; `CONFIG_KPM` disabled
- License: see `LICENSE` (copied from the upstream repository)

The kernel build sources and UAPI headers match the pinned upstream commit.
The import omits the upstream `.clangd.example` and `.vscode/` editor files.
The ordinary ACK build consumes this A5-specific integration; it does not run
upstream `setup.sh` or modify generic driver registration files.
