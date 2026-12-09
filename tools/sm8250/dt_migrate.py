#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Deterministic 4.19 -> 5.15 SM8250 (Kona) Device Tree migrator.

Modifies a stock 4.19 base DTB in-place while preserving 100% of __symbols__
so the device's untouched stock DTBO overlays cleanly via ABL or fdtoverlay.
"""

import argparse
from collections import OrderedDict
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
GCC_MAP_PATH = SCRIPT_DIR / "gcc_kona_to_sm8250.json"


class DTNode:
    def __init__(self, name: str):
        self.name = name
        self.props: OrderedDict[str, str | None] = OrderedDict()
        self.children: OrderedDict[str, DTNode] = OrderedDict()

    def get(self, path: str) -> "DTNode | None":
        if path in ("", "/"):
            return self
        cur = self
        for part in path.strip("/").split("/"):
            if part not in cur.children:
                return None
            cur = cur.children[part]
        return cur

    def ensure(self, path: str) -> "DTNode":
        cur = self
        for part in path.strip("/").split("/"):
            if part not in cur.children:
                cur.children[part] = DTNode(part)
            cur = cur.children[part]
        return cur

    def walk(self, prefix: str = ""):
        full = prefix if prefix else "/"
        yield full, self
        for name, child in self.children.items():
            cpath = f"{prefix}/{name}" if prefix else f"/{name}"
            yield from child.walk(cpath)


def parse_dts(text: str) -> DTNode:
    root: DTNode | None = None
    stack: list[DTNode] = []
    buf = ""

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("/dts-v1/") or line.startswith("/plugin/") or line.startswith("/memreserve/"):
            continue
        if buf:
            line = buf + " " + line
            buf = ""

        if line.endswith("{"):
            name = line[:-1].strip()
            node = DTNode(name)
            if not stack:
                root = node
            else:
                stack[-1].children[name] = node
            stack.append(node)
        elif line == "};":
            if stack:
                stack.pop()
        elif line.endswith(";"):
            stmt = line[:-1].strip()
            if "=" in stmt:
                k, v = stmt.split("=", 1)
                stack[-1].props[k.strip()] = v.strip()
            else:
                stack[-1].props[stmt] = None
        else:
            # Multi-line property value
            buf = line

    if root is None:
        raise ValueError("Failed to parse DTS root node")
    return root


def serialize_dts(root: DTNode) -> str:
    lines = ["/dts-v1/;", ""]

    def emit(node: DTNode, indent: int):
        pad = "\t" * indent
        lines.append(f"{pad}{node.name} {{")
        for k, v in node.props.items():
            if v is None:
                lines.append(f"{pad}\t{k};")
            else:
                lines.append(f"{pad}\t{k} = {v};")
        for child in node.children.values():
            lines.append("")
            emit(child, indent + 1)
        lines.append(f"{pad}}};")

    emit(root, 0)
    lines.append("")
    return "\n".join(lines)


def collect_phandles(root: DTNode) -> set[int]:
    used: set[int] = set()
    for _, node in root.walk():
        for k in ("phandle", "linux,phandle"):
            v = node.props.get(k)
            if v:
                m = re.search(r"0x[0-9a-fA-F]+|\d+", v)
                if m:
                    used.add(int(m.group(0), 0))
    return used


def parse_u32_cells(val: str) -> list[int] | None:
    val = val.strip()
    if not (val.startswith("<") and val.endswith(">")):
        return None
    inner = val[1:-1].strip()
    if not inner:
        return []
    return [int(tok, 0) for tok in inner.split()]


def fmt_u32_cells(cells: list[int]) -> str:
    return "<" + " ".join(f"0x{c:x}" if c >= 10 else f"0x{c:02x}" for c in cells) + ">"


class PhandleAllocator:
    def __init__(self, used: set[int]):
        self.next_id = max(used, default=0x100) + 1
        self.allocated: dict[str, int] = {}

    def alloc(self, label: str) -> int:
        val = self.next_id
        self.next_id += 1
        self.allocated[label] = val
        return val


def migrate_tree(root: DTNode, alloc: PhandleAllocator, gcc_map: dict[int, int]) -> dict:
    report = {
        "gcc_phandle": None,
        "gcc_clocks_remapped": 0,
        "i2c_dma_stripped": [],
        "qup_compat_fixed": [],
        "bt_fifo_injected": [],
        "pas_migrated": [],
        "glink_injected": [],
        "pcie_fixed": [],
        "allocated_phandles": {},
    }

    # --- R01: GCC controller + usb3 pipe clock + full-tree clock ID remapping ---
    gcc = root.get("/soc/qcom,gcc@100000")
    if gcc is None:
        raise RuntimeError("Missing /soc/qcom,gcc@100000 in base DTB")

    gcc_phandle_cells = parse_u32_cells(gcc.props.get("phandle", ""))
    if not gcc_phandle_cells:
        raise RuntimeError("Missing phandle on /soc/qcom,gcc@100000")
    gcc_phandle = gcc_phandle_cells[0]
    report["gcc_phandle"] = hex(gcc_phandle)

    gcc.props["compatible"] = '"qcom,gcc-sm8250"'

    # Inject fixed usb3 pipe clock referenced by 5.15 gcc-sm8250 if absent
    clocks_node = root.ensure("/soc/clocks")
    pipe_clk = clocks_node.children.get("usb3-phy-wrapper-gcc-usb30-pipe-clk")
    if pipe_clk is None:
        pipe_ph = alloc.alloc("usb3_pipe_clk")
        pipe_clk = DTNode("usb3-phy-wrapper-gcc-usb30-pipe-clk")
        pipe_clk.props["compatible"] = '"fixed-clock"'
        pipe_clk.props["#clock-cells"] = "<0x00>"
        pipe_clk.props["clock-frequency"] = "<0x7735940>"
        pipe_clk.props["phandle"] = f"<0x{pipe_ph:x}>"
        clocks_node.children["usb3-phy-wrapper-gcc-usb30-pipe-clk"] = pipe_clk
    else:
        pipe_ph = parse_u32_cells(pipe_clk.props["phandle"])[0]

    # Remap every <&gcc old_id> pair in 'clocks' properties across the whole tree
    for path, node in root.walk():
        if "clocks" not in node.props or node.props["clocks"] is None:
            continue
        cells = parse_u32_cells(node.props["clocks"])
        if not cells:
            continue
        changed = False
        i = 0
        while i + 1 < len(cells):
            if cells[i] == gcc_phandle and cells[i + 1] in gcc_map:
                cells[i + 1] = gcc_map[cells[i + 1]]
                report["gcc_clocks_remapped"] += 1
                changed = True
                i += 2
            else:
                i += 1
        if changed:
            node.props["clocks"] = fmt_u32_cells(cells)

    # --- R02: CPUFreq-HW / EPSS ---
    cpufreq = root.get("/soc/qcom,cpufreq-hw")
    if cpufreq and cpufreq.props.get("compatible") == '"qcom,cpufreq-hw-epss"':
        cpufreq.props["compatible"] = '"qcom,cpufreq-epss"'

    # --- R03 & R04: ADSP / SLPI / CDSP PAS + SLPI/CDSP glink-edge + ADSP APRv2 ---
    ipcc_mproc_val = None
    dsps = root.get("/soc/qcom,glink/dsps")
    if dsps and "mboxes" in dsps.props:
        ipcc_mproc_val = dsps.props["mboxes"]
    dsps_irq = dsps.props.get("interrupts") if dsps else None

    slpi_phandle = None
    pas_specs = {
        "adsp": ("qcom,kona-adsp-pas", None),
        "slpi": ("qcom,kona-slpi-pas", ("slpi", "dsps", 3, 2)),
        "cdsp": ("qcom,kona-cdsp-pas", ("cdsp", "cdsp", 5, 7)),
    }
    for path, node in list(root.walk()):
        if node.props.get("compatible") != '"qcom,pil-tz-generic"':
            continue
        fw = (node.props.get("qcom,firmware-name") or "").strip('"')
        if fw not in pas_specs:
            continue
        compat, glink_cfg = pas_specs[fw]
        node.props["compatible"] = f'"{compat}"'
        node.props["interrupt-names"] = r'"wdog\0fatal\0handover\0ready\0stop-ack"'
        if "qcom,smem-state-names" in node.props:
            node.props["qcom,smem-state-names"] = '"stop"'
        for drop in ("mboxes", "mbox-names", "qcom,signal-aop"):
            node.props.pop(drop, None)
        if "reg-names" not in node.props:
            node.props["reg-names"] = r'"vdd_cx\0vdd_mx"'
        if "vdd_cx-uV-uA" not in node.props and "qcom,vdd_cx-uV-uA" in node.props:
            node.props["vdd_cx-uV-uA"] = node.props["qcom,vdd_cx-uV-uA"]
        if "vdd_mx-uV-uA" not in node.props and "qcom,vdd_mx-uV-uA" in node.props:
            node.props["vdd_mx-uV-uA"] = node.props["qcom,vdd_mx-uV-uA"]
        if fw == "slpi":
            if "phandle" in node.props:
                slpi_phandle = parse_u32_cells(node.props["phandle"])[0]
            else:
                slpi_phandle = alloc.alloc("slpi_pas")
                node.props["phandle"] = f"<0x{slpi_phandle:x}>"

        if glink_cfg and "glink-edge" not in node.children and ipcc_mproc_val:
            label, glink_label, remote_pid, qrtr_net_id = glink_cfg
            edge = DTNode("glink-edge")
            edge.props["interrupts"] = dsps_irq if (fw == "slpi" and dsps_irq) else "<0x00 0x240 0x01>"
            edge.props["mboxes"] = ipcc_mproc_val
            edge.props["label"] = f'"{label}"'
            edge.props["qcom,remote-pid"] = f"<0x{remote_pid:x}>"
            edge.props["qcom,glink-label"] = f'"{glink_label}"'

            qrtr = DTNode(f"qcom,{label}_qrtr")
            qrtr.props["compatible"] = '"qcom,glink-qrtr"'
            qrtr.props["qcom,glink-channels"] = '"IPCRTR"'
            qrtr.props["qcom,net-id"] = f"<0x{qrtr_net_id:x}>"
            edge.children[qrtr.name] = qrtr

            node.children["glink-edge"] = edge
            report["glink_injected"].append(path)

        report["pas_migrated"].append(path)

    ssc_sensors = root.get("/soc/qcom,msm-ssc-sensors")
    if ssc_sensors and slpi_phandle is not None:
        ssc_sensors.props["qcom,rproc-handle"] = f"<0x{slpi_phandle:x}>"

    adsp_glink = root.get("/soc/qcom,glink/adsp")
    if adsp_glink:
        adsp_glink.props["label"] = '"lpass"'
        apr = adsp_glink.children.get("qcom,apr_tal_rpmsg")
        if apr:
            apr.props["compatible"] = '"qcom,apr-v2"'
            apr.props["qcom,apr-domain"] = "<0x04>"

    # --- R05: GENI I2C GPI-DMA stripping + QUP wrapper compat + BT UART FIFO ---
    for path, node in root.walk():
        compat = node.props.get("compatible") or ""
        if '"qcom,i2c-geni"' in compat:
            if "dmas" in node.props or "dma-names" in node.props:
                node.props.pop("dmas", None)
                node.props.pop("dma-names", None)
                report["i2c_dma_stripped"].append(path)
        if '"qcom,qupv3-geni-se"' in compat:
            node.props["compatible"] = '"qcom,geni-se-qup"'
            report["qup_compat_fixed"].append(path)
        if '"qcom,msm-geni-serial-hs"' in compat:
            node.props["qcom,force-fifo-mode"] = None
            report["bt_fifo_injected"].append(path)

    # --- R06: PCIe RC0/RC2 + CNSS2 QCA6390 ---
    for pcie_path in ("/soc/qcom,pcie@1c00000", "/soc/qcom,pcie@1c10000"):
        pcie = root.get(pcie_path)
        if pcie:
            pcie.props["device_type"] = '"pci"'
            pcie.props["bus-range"] = "<0x00 0x01>"
            report["pcie_fixed"].append(pcie_path)

    cnss = root.get("/soc/qcom,cnss-qca6390@b0000000")
    if cnss:
        cnss.props["qcom,wlan"] = None
        cnss.props["qcom,same-dt-multi-dev"] = None

    # --- R08: Core SoC contract fixes ---
    scm = root.ensure("/firmware/qcom_scm")
    if "compatible" not in scm.props:
        scm.props["compatible"] = '"qcom,scm"'

    dma_dev = root.ensure("/soc/dma_dev")
    if "compatible" not in dma_dev.props:
        dma_dev.props["compatible"] = '"qcom,msm-dma-dev"'

    pdc = root.get("/soc/interrupt-controller@b220000")
    if pdc and '"qcom,pdc"' not in (pdc.props.get("compatible") or ""):
        pdc.props["compatible"] = r'"qcom,sm8250-pdc\0qcom,pdc"'

    tlmm = root.get("/soc/pinctrl@f000000")
    if tlmm:
        tlmm.props["gpio-reserved-ranges"] = "<0x1c 0x04 0x28 0x04>"
        for wcd in ("wcd938x_reset_active", "wcd938x_reset_sleep"):
            mux = tlmm.get(f"{wcd}/mux")
            if mux and mux.props.get("function") == '"func2"':
                mux.props["function"] = '"gpio"'

    for rsc_path in ("/soc/rsc@18200000", "/soc/rsc@af20000"):
        rsc = root.get(rsc_path)
        if rsc and "qcom,drv-count" not in rsc.props:
            rsc.props["qcom,drv-count"] = "<0x03>"

    # --- R09: USB QMP PHY (3-cell -> 2-cell) + DWC3 + MDSS/KGSL ---
    ssphy = root.get("/soc/ssphy@88e8000")
    if ssphy and "qcom,qmp-phy-init-seq" in ssphy.props:
        cells = parse_u32_cells(ssphy.props["qcom,qmp-phy-init-seq"])
        if cells and len(cells) % 3 == 0:
            compact = []
            for i in range(0, len(cells), 3):
                compact.extend((cells[i], cells[i + 1]))
            ssphy.props["qcom,qmp-phy-init-seq"] = fmt_u32_cells(compact)

    dwc3 = root.get("/soc/ssusb@a600000/dwc3@a600000")
    if dwc3 and dwc3.props.get("dr_mode") == '"drd"':
        dwc3.props["dr_mode"] = '"otg"'

    mdp = root.get("/soc/qcom,mdss_mdp@ae00000")
    if mdp:
        mdp.props["qcom,sde-ubwc-version"] = "<0x40000000>"
        unsec_cb = mdp.children.get("qcom,smmu_sde_unsec_cb")
        if unsec_cb:
            unsec_cb.props["qcom,mdp-only-splash-memory"] = None

    report["allocated_phandles"] = {k: hex(v) for k, v in alloc.allocated.items()}
    return report


def find_tool(name: str, fallback: str | None = None) -> str:
    found = shutil.which(name)
    if found:
        return found
    if fallback and Path(fallback).exists():
        return fallback
    raise SystemExit(f"Required tool '{name}' not found in PATH")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--in-dtb", required=True, type=Path)
    ap.add_argument("--stock-dtbo", type=Path)
    ap.add_argument("--out-dtb", required=True, type=Path)
    ap.add_argument("--report", type=Path)
    ap.add_argument("--dtc", type=str)
    ap.add_argument("--fdtoverlay", type=str)
    args = ap.parse_args()

    dtc = args.dtc or find_tool("dtc", "/home/bruce/kernel_build/.kernel-sources/e5-src/scripts/dtc/dtc")
    raw_dts = subprocess.check_output(
        [dtc, "-I", "dtb", "-O", "dts", str(args.in_dtb)],
        stderr=subprocess.DEVNULL,
        text=True,
    )
    root = parse_dts(raw_dts)
    used_phandles = collect_phandles(root)

    if args.stock_dtbo:
        dtbo_dts = subprocess.check_output(
            [dtc, "-I", "dtb", "-O", "dts", str(args.stock_dtbo)],
            stderr=subprocess.DEVNULL,
            text=True,
        )
        used_phandles |= collect_phandles(parse_dts(dtbo_dts))

    raw_map = json.loads(GCC_MAP_PATH.read_text())
    gcc_map = {int(k): int(v["new_id"]) for k, v in raw_map.items()}

    alloc = PhandleAllocator(used_phandles)
    report = migrate_tree(root, alloc, gcc_map)

    args.out_dtb.parent.mkdir(parents=True, exist_ok=True)
    out_dts = args.out_dtb.with_suffix(".dts")
    out_dts.write_text(serialize_dts(root))

    subprocess.run(
        [dtc, "-@", "-I", "dts", "-O", "dtb", "-o", str(args.out_dtb), str(out_dts)],
        check=True,
        stderr=subprocess.DEVNULL,
    )

    report["out_dtb"] = str(args.out_dtb)
    report["out_dtb_size"] = args.out_dtb.stat().st_size

    if args.stock_dtbo:
        fdtoverlay = args.fdtoverlay or find_tool(
            "fdtoverlay",
            "/home/bruce/kernel_build/fx3_device_analysis/review-blur-20261205/lm-roi-replay/work/vendor-out/scripts/dtc/fdtoverlay",
        )
        merged = args.out_dtb.with_name(args.out_dtb.stem + ".merged.dtb")
        subprocess.run(
            [fdtoverlay, "-i", str(args.out_dtb), "-o", str(merged), str(args.stock_dtbo)],
            check=True,
        )
        report["fdtoverlay_check"] = "PASS"
        report["merged_dtb_size"] = merged.stat().st_size

    if args.report:
        args.report.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
