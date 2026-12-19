# SM8250 module manifests

`module_manifest.py` is a host-only, read-only inventory and comparison tool.
Its `--root` is the extracted `lib/modules/5.15` directory itself. Every item
path in JSON is relative to that directory. Target (`findx3` or `kebab`) and
partition (`boot` or `vendor`) are mandatory; a directory name never supplies
identity implicitly.

## Commands

Create a local lock from an extracted archive tree. The image path is streamed
to hash it and is never written into the manifest. `--output` is optional; with
it omitted, JSON goes to stdout. An explicit output must be outside the module
root and must not already exist.

```sh
python3 tools/sm8250/module_manifest.py inspect \
  --root "$MODULE_ROOT" --target findx3 --partition boot \
  --source-id findx3-r5 --source-image "$BOOT_IMAGE" \
  --output /tmp/findx3-boot.json
```

Validate a later tree against that explicit lock:

```sh
python3 tools/sm8250/module_manifest.py validate \
  --root "$MODULE_ROOT" --manifest /tmp/findx3-boot.json \
  --target findx3 --partition boot --source-image "$BOOT_IMAGE"
```

Resolve board lists and compare them with the same target/partition lock:

```sh
python3 tools/sm8250/module_manifest.py board \
  --repo . --target kebab --partition vendor \
  --manifest /tmp/kebab-vendor.json
```

Use `--feature TOUCH_SYNA=no` to explicitly turn off a board feature while
resolving its lists. Without a lock, `board` reports `INDETERMINATE` and exits
nonzero. An incomplete board list, an unknown list entry, an unclosed
dependency, or a target/partition mismatch also exits nonzero. `inspect`
reports findings in its JSON rather than changing or repairing the source
tree. `validate` never adds, removes, or copies files.

Board expansion order is common list, enabled feature lists in `board.mk`
declaration order, then target-specific extra list. Feature lists live at
`boards/features/<feature>/modules.<partition>`. Disabled features contribute
no entries. Duplicate names remain visible as findings.

## Stage a native first-stage tree

Use the verified core output and directories containing the assembled build
artifacts for one board. Point each input at its artifact directory to avoid
collecting duplicate copies from intermediate build trees. Set `STOCK_DIR` to
the matching `extract-stock` directory containing the summary and selected DTBO.

```sh
export OPLUS_TARGET=kebab  # or findx3
work=$(mktemp -d)
export DTB_OUT_DIR="$work/dtb"
./build.sh dtb --stock-dir "$STOCK_DIR"
./build.sh stage-boot-modules --kernel-out "$KDIR" \
  --artifact-dir "$OPLUS_ARTIFACTS" --artifact-dir "$QCOM_ARTIFACTS" \
  --module-root "$work/modules" --manifest "$work/native.json"
./build.sh pack-boot --native-modules --stock-dir "$STOCK_DIR" \
  --stock-boot "$STOCK_BOOT" --kernel-image "$KDIR/arch/arm64/boot/Image" \
  --vmlinux-symvers "$KDIR/vmlinux.symvers" --module-root "$work/modules" \
  --module-manifest "$work/native.json" --strip-debug --validate-only
```

Use repeated `--artifact-dir` or individual `--artifact FILE.ko` inputs as
needed. The output contains the selected modules and generated `modules.load`
and `modules.dep`. It does not import donor options or overrides. The manifest
binds the tree to the kernel Image SHA-256. Packaging rechecks the board lists,
module metadata, kernel vermagic and first-stage symbol CRC closure before
considering optional vendor providers. Use the matching core's
`vmlinux.symvers`. The native path rejects legacy CRC exceptions.

Standalone DT builds may skip overlay validation. Packaging requires the
selected stock overlay to have passed and the report to match its hash.
Choose an explicit `--dtb` and `--dtb-report` if both legacy and native pairs
exist. Without `--native-modules`, the historical archive locks still apply.

## Extract a pinned boot archive

Use the target's pinned historical boot image from the inventory as input. The
extractor verifies its archive SHA/size for the selected target, parses the
pinned legacy Boot v2 donor and ramdisk, checks the complete CPIO module-set
digest against the board profile, and writes only regular files beneath
`lib/modules/5.15/`.

```sh
python3 tools/sm8250/extract_boot_modules.py \
  --target findx3 --archive "$FINDX3_BOOT_ARCHIVE" \
  --output /tmp/findx3-r5-modules
```

The output directory must not already exist; its parent must exist. The command
creates `module-root/` and the adjacent `module_manifest.json`. Pass
`/tmp/findx3-r5-modules/module-root` as `--module-root`, and use the adjacent
JSON as the `--module-manifest` lock. The root contains every regular module
tree file at its original relative path, including `fx3_override/`, and retains
each regular file's mode. It does not create a boot image. The printed summary
includes the profile-checked normalized module-set count and digest.

Repeat with `--target kebab`, its pinned OnePlus 8T boot archive, and a distinct
new `--output` path for that target. A wrong-target image, duplicate or unsafe
CPIO path, special module-tree entry, malformed CPIO, profile mismatch, or
existing output path fails without leaving an output directory.

## Manifest contract

The JSON uses schema `sm8250.module-manifest`, version 1:

- `target`, `partition`, and `source` identify the lock. Both `source.id` and
  a valid `source.image_sha256` are required for a determinate validation.
  `validate --source-image` can independently check the image identity.
- `files` lists every regular file beneath the module root, including all
  `.ko`, `modules.*` metadata, and unrecognized files. Each row carries its
  relative `path`, SHA-256, four-digit octal `mode`, and `kind`. Modes are
  recorded from the extracted tree; uid/gid are intentionally not inferred
  from host filesystem ownership.
- `modules` lists normal `.ko` files with `present: true`, hash, mode, load
  position, and `load_state`: `early` means present in `modules.load`,
  `on_demand` means represented in `modules.dep` but absent from the early
  list, and `present_only` means present in the tree but in neither load list
  nor dependency graph.
- `load_order` carries the exact UTF-8 content and hash of `modules.load`, plus
  its parsed ordered items. `dependencies` does the same for `modules.dep` and
  preserves the original row order and each row's dependency order.
- `fx3_override` holds each file under `fx3_override/` separately from normal
  modules. `files` and `fx3_override` preserve its source-relative path for
  exact archive reconstruction; these files are not folded into `modules`,
  `modules.load`, or the standard board lists and receive no guessed remapping.
- `findings` and `status` retain known gaps. A tree without source identity is
  `INDETERMINATE`; a hash match against a lock that carries known findings is
  `VERIFIED_WITH_BASELINE_FINDINGS`, not a clean baseline.

The scanner hashes all files, so vendor `modules.alias`, `modules.options`,
and `modules.softdep` are covered even though the ordered module closure is
derived from `modules.load` and `modules.dep`. Missing files, unexpected files,
hash or mode changes, duplicate entries, dangling dependencies, and load-order
inversions are reported instead of being inferred as acceptable.

## Archive observations

The paired Find X3 r5 and OnePlus 8T v61/v3 module trees were checked from the
local archives before authoring this tool. The boot trees differ in membership;
the Find X3 boot contains six files under `fx3_override/`. `i2c-qcom-geni.ko`
is present in the boot tree but is absent from `modules.load` and
`modules.dep`, so it is classified `present_only`. Vendor module lists also
differ by target. These facts are reported per manifest and are not converted
into board list entries or package inputs automatically.

For downstream packers, consume one explicit manifest for the requested
target and partition, copy the complete `files` set at its recorded relative
paths (including `fx3_override/...`), and verify each file's hash and mode
after staging. Use `modules` for the standard `.ko` cohort; the separate
override files must not be remapped or added to `modules.load`. Use
`load_order.content` and `dependencies.content` when exact control-file bytes
are required. Never use directory scanning as a substitute for a selected
manifest. Boot CPIO uid/gid should come from source archive metadata, not the
host uid/gid visible while inspecting an extracted directory.
