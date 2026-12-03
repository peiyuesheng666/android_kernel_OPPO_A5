# SukiSU Nova source pin

- Project: https://github.com/SukiSU-Nova/SukiSU-Nova
- Release: v3.0.0
- Commit: c60f21b9e00e35e898f8d21e0612465b76b9beec
- Imported path: `kernel/` into this A5 driver directory
- Integration: built-in `CONFIG_KSU=y`; `CONFIG_KPM` disabled
- License: see `LICENSE` (copied from the upstream repository)

The source under `kernel/` is copied verbatim from the pinned upstream commit.
The ordinary ACK build consumes this A5-specific integration; it does not run
upstream `setup.sh` or modify generic driver registration files.
