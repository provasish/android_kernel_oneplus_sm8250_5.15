# Contributing & Commit Message Guidelines

This repository follows the standard Linux kernel commit message style
(`Documentation/process/submitting-patches.rst`).

## Commit Message Format

```text
<subsystem>: <concise imperative summary, <= 72 chars, no trailing period>

Explain *why* the change is needed: what broke, what invariant or hardware
constraint caused it, and why this fix is the right approach. Wrap lines at
72 characters. Keep it clear and factual without pasting raw logs.

Signed-off-by: Your Name <your.email@example.com>
```

### Examples

- `net: rmnet: restore 4.19 QMAP UL aggregation UAPI compatibility`
- `bus: mhi: host: avoid BAR MMIO during shutdown on dead PCIe link`
- `oplus: kmsg_wb: fall back to kernel_log when oplusreserve5 is absent`
- `boards: kebab: add OnePlus 8T (19805) target configuration`

## Rules

1. **One logical change per commit**: Do not mix unrelated subsystem fixes
   or board configs in the same commit.
2. **Board-agnostic core**: Never add device-specific `#ifdef` guards to
   core kernel files; use Device Tree properties, module parameters, or
   `OPLUS_FEATURE_*` module selection instead.
3. **No binaries or secrets**: Never commit `.img`, `.ko`, `.dtbo`, firmware
   blobs, or personal device logs/identifiers.
