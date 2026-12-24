# RMX3371 / RE54E4L1

One command builds the kernel, all modules and both device trees (21623 and
21733) and packs a zip for recovery:

```sh
git submodule update --init KernelSU
./build.sh rmx3371-zip --ksu        # KernelSU built in (default)
./build.sh rmx3371-zip --no-ksu     # without KernelSU
./build.sh rmx3371-zip --both       # one zip of each
```

The zips land in `out/rmx3371/zip`, build logs in `out/rmx3371/log`.
`--help` lists the options (`--out`, `--clang`, `--ak3`, `--tag`, `--config`,
`--clean`, `-j`).

Needed: clang r416183b1 (in `../clang-r416183b1`, or give `--clang DIR`),
`aarch64-linux-gnu` binutils, `depmod`, `zip`, `python3` and the usual kernel
build tools. AnyKernel3 is taken from `../AnyKernel3`, otherwise cloned.

## Configuration

`arch/arm64/configs/vendor/sm8250_515_defconfig`, plus:

| File | Used for |
|---|---|
| `configs/common.config` | both kinds of build |
| `configs/ksu.config` | `--ksu` |
| `configs/noksu.config` | `--no-ksu` |
| `--config FILE` | your own lines, applied last |

The build stops if Kconfig does not accept one of the lines.

The KernelSU submodule is needed for `--no-ksu` too, because `drivers/Kconfig`
reads its menu.

## Without KernelSU

Wi-Fi, Bluetooth and camera modules are loaded by the kernel itself, so they do
not need root. Two things the KernelSU build does after boot are different:

- `fix_media.sh` (photos and screenshots not saving) runs once in recovery while
  flashing. It can only do that if recovery has decrypted `/data`.
- Three vendor services this kernel cannot support are not stopped, so they keep
  restarting in the background. With Magisk installed the helper script does run.

## Checks

`check_zip.py` runs on every zip before it gets its final name: every module
must find its symbols with the right version in the kernel or in a module loaded
earlier, both device trees must be there, and KernelSU must be present or absent
as asked. See `anykernel/README.md` for the zip itself.
