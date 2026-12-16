#!/vendor/bin/sh
# Unified SM8250 (OnePlus 8T KB2000 & OPPO Find X3 PEDM00) Linux 5.15 SDX55M
# Stage 5A state-machine modem bring-up sequencer.
#
# Design constraints (VERIFIED under SELinux Enforcing u:r:vendor_qti_init_shell:s0):
#   * Pure /vendor/bin/sh built-ins + /vendor/bin/{getprop,setprop,log,date,sleep}
#     only: NO awk (Permission denied), NO qrtr-lookup (no qipcrtr_socket),
#     NO /proc/uptime or /proc/version reads (SELinux denied).
#   * Oneshot execution: exits cleanly upon reaching radio_ready or timeout;
#     zero background polling daemons / zero extra timerfd wakeups.
#   * Dual-compatible with both legacy vendor.radio.fx3_modem_* and
#     vendor.radio.sm8250_modem_* triggers, plus structured Stage 5A state
#     machine property: vendor.radio.sm8250_modem_state
#       init -> esoc_ready -> pm_ready -> waiting_boot_completed ->
#       qcril_starting -> mhi_mission -> qcril_ready -> radio_ready
#   * Phase 5A preserves the proven sys.boot_completed=1 gate while recording
#     full per-stage telemetry (and supports --probe-only dry-run audit).

GP=/vendor/bin/getprop
SP=/vendor/bin/setprop
LOG=/vendor/bin/log
DATE=/vendor/bin/date
TAG=sm8250_modem

PROBE_ONLY=0
if [ "$1" = "--probe-only" ]; then
    PROBE_ONLY=1
fi

now_s() {
    $DATE +%s 2>/dev/null || echo 0
}

T0=$(now_s)

elapsed_s() {
    local cur
    cur=$(now_s)
    if [ "$cur" -ge "$T0" ] 2>/dev/null; then
        echo $((cur - T0))
    else
        echo 0
    fi
}

log_i() {
    if [ "$PROBE_ONLY" = "1" ]; then
        echo "[I +$(elapsed_s)s] $*"
    else
        $LOG -p i -t "$TAG" "[+$(elapsed_s)s] $*"
    fi
}

log_w() {
    if [ "$PROBE_ONLY" = "1" ]; then
        echo "[W +$(elapsed_s)s] $*"
    else
        $LOG -p w -t "$TAG" "[+$(elapsed_s)s] $*"
    fi
}

set_prop() {
    if [ "$PROBE_ONLY" = "1" ]; then
        echo "  [dry-setprop] $1=$2"
    else
        $SP "$1" "$2"
    fi
}

set_state() {
    set_prop vendor.radio.sm8250_modem_state "$1"
    log_i "state=$1 ${2:-}"
}

read_line() {
    local p="$1"
    local v=""
    if [ -r "$p" ]; then
        read -r v < "$p" 2>/dev/null || v=""
    fi
    echo "$v"
}

check_esoc_mhi_loaded() {
    ESOC_MOD=0
    SHIM_MOD=0
    SUBSYS_NAME=""
    MHI_PCI_MOD="none"

    [ -d /sys/module/qcom_esoc ] && ESOC_MOD=1
    [ -d /sys/module/fx3_esoc_subsys_shim ] && SHIM_MOD=1
    SUBSYS_NAME=$(read_line /sys/bus/msm_subsys/devices/subsys0/name)
    if [ -d /sys/module/sm8250_mhi_pci ]; then
        MHI_PCI_MOD="sm8250_mhi_pci"
    elif [ -d /sys/module/mhi_pci_generic ]; then
        MHI_PCI_MOD="mhi_pci_generic"
    elif [ -d /sys/module/fx3_mhi_pci ]; then
        MHI_PCI_MOD="fx3_mhi_pci"
    fi

    if [ "$ESOC_MOD" = "1" ] && [ "$SHIM_MOD" = "1" ] && \
       [ "$SUBSYS_NAME" = "esoc0" ] && [ "$MHI_PCI_MOD" != "none" ]; then
        return 0
    fi
    return 1
}

check_pm_deps() {
    SVC_PER_MGR=$($GP init.svc.vendor.per_mgr)
    SVC_PER_PROXY=$($GP init.svc.vendor.per_proxy)
    SVC_MDM_HELPER=$($GP init.svc.vendor.mdm_helper)
    SVC_QRTR_NS=$($GP init.svc.vendor.qrtr-ns)
    SVC_TFTP=$($GP init.svc.vendor.tftp_server)

    DEP_PM=0; [ "$SVC_PER_MGR" = "running" ] && DEP_PM=1
    DEP_PX=0; [ "$SVC_PER_PROXY" = "running" ] && DEP_PX=1
    DEP_MDM=0; [ "$SVC_MDM_HELPER" = "running" ] && DEP_MDM=1
    DEP_QRTR=0; [ "$SVC_QRTR_NS" = "running" ] && DEP_QRTR=1
    DEP_TFTP=0; [ "$SVC_TFTP" = "running" ] && DEP_TFTP=1

    if [ "$DEP_PM" = "1" ] && [ "$DEP_PX" = "1" ] && \
       [ "$DEP_MDM" = "1" ] && [ "$DEP_QRTR" = "1" ] && [ "$DEP_TFTP" = "1" ]; then
        return 0
    fi
    return 1
}

scan_amss_channels() {
    MHI_CNT=0
    HAS_IPCR=0
    HAS_IP_HW0=0
    HAS_RMNET_CTL=0
    HAS_EFS=0
    HAS_QMI0=0
    HAS_SAHARA=0
    HAS_NON_SAHARA=0
    HAS_RMNET_MHI0=0

    RPROC3_STATE=$(read_line /sys/class/remoteproc/remoteproc3/state)
    SUBSYS0_STATE=$(read_line /sys/bus/msm_subsys/devices/subsys0/state)

    for d in /sys/bus/mhi/devices/mhi1_*; do
        [ -d "$d" ] || continue
        MHI_CNT=$((MHI_CNT + 1))
        case "$d" in
            */mhi1_IPCR)      HAS_IPCR=1; HAS_NON_SAHARA=1 ;;
            */mhi1_IP_HW0)    HAS_IP_HW0=1; HAS_NON_SAHARA=1 ;;
            */mhi1_RMNET_CTL) HAS_RMNET_CTL=1; HAS_NON_SAHARA=1 ;;
            */mhi1_EFS)       HAS_EFS=1; HAS_NON_SAHARA=1 ;;
            */mhi1_QMI0)      HAS_QMI0=1; HAS_NON_SAHARA=1 ;;
            */mhi1_SAHARA)    HAS_SAHARA=1 ;;
            *)                HAS_NON_SAHARA=1 ;;
        esac
    done

    [ -d /sys/class/net/rmnet_mhi0 ] && HAS_RMNET_MHI0=1

    # Full AMSS mission-mode contract: remoteproc3 running, subsys0 ONLINE,
    # QRTR transport (mhi1_IPCR), data plane (mhi1_IP_HW0), QMAP control
    # (mhi1_RMNET_CTL), and EFS sync (mhi1_EFS) all enumerated.
    if [ "$RPROC3_STATE" = "running" ] && [ "$SUBSYS0_STATE" = "ONLINE" ] && \
       [ "$HAS_IPCR" = "1" ] && [ "$HAS_IP_HW0" = "1" ] && \
       [ "$HAS_RMNET_CTL" = "1" ] && [ "$HAS_EFS" = "1" ]; then
        return 0
    fi
    return 1
}

# 0. Kernel gate: 5.15 external SDX55M only; strict no-op on 4.19.
if [ ! -d /sys/module/fx3_esoc_subsys_shim ]; then
    if [ "$PROBE_ONLY" = "1" ]; then
        echo "probe: fx3_esoc_subsys_shim absent (not 5.15 SDX55M); would exit 0"
    fi
    exit 0
fi

DEVICE=$($GP ro.product.device)
MODEL=$($GP ro.product.model)
BASEBAND=$($GP ro.baseband)

# Probe-only dry-run mode (zero side effects, safe for live SELinux audit)
if [ "$PROBE_ONLY" = "1" ]; then
    log_i "probe-only start device=$DEVICE model=$MODEL baseband=$BASEBAND"
    check_esoc_mhi_loaded && ESOC_OK=1 || ESOC_OK=0
    check_pm_deps && PM_OK=1 || PM_OK=0
    scan_amss_channels && AMSS_OK=1 || AMSS_OK=0
    LOCK_VAL=$($GP vendor.radio.qcril_pre_init_lock_held)
    BOOT_VAL=$($GP sys.boot_completed)
    QCRILD_SVC=$($GP init.svc.vendor.qcrild)
    QCRILD2_SVC=$($GP init.svc.vendor.qcrild2)
    IMS_RTP_SVC=$($GP init.svc.vendor.ims_rtp_daemon)
    NETMGRD_SVC=$($GP init.svc.vendor.netmgrd)
    echo "probe_result: esoc_ok=$ESOC_OK(mod=$MHI_PCI_MOD,subsys=$SUBSYS_NAME) pm_ok=$PM_OK(pm=$DEP_PM,px=$DEP_PX,mdm=$DEP_MDM,qrtr=$DEP_QRTR,tftp=$DEP_TFTP) boot=$BOOT_VAL amss_ok=$AMSS_OK(rproc3=$RPROC3_STATE,subsys0=$SUBSYS0_STATE,mhi_cnt=$MHI_CNT,ipcr=$HAS_IPCR,ip_hw0=$HAS_IP_HW0,rmnet_ctl=$HAS_RMNET_CTL,efs=$HAS_EFS,qmi0=$HAS_QMI0,net=$HAS_RMNET_MHI0) qcrild=$QCRILD_SVC qcrild2=$QCRILD2_SVC lock=$LOCK_VAL netmgrd=$NETMGRD_SVC ims_rtp=$IMS_RTP_SVC"
    exit 0
fi

# 1. Idempotency / re-entrancy guard (both mdm_helper and boot_completed may trigger)
CUR_READY=$($GP vendor.radio.sm8250_modem_ready)
FX3_READY=$($GP vendor.radio.fx3_modem_ready)
CUR_STATE=$($GP vendor.radio.sm8250_modem_state)
if [ "$CUR_READY" = "1" ] || [ "$FX3_READY" = "1" ]; then
    exit 0
fi
case "$CUR_STATE" in
    init|esoc_ready|pm_ready|waiting_boot_completed|qcril_starting|mhi_mission|qcril_ready|radio_ready)
        log_i "already active (state=$CUR_STATE); skipping duplicate trigger"
        exit 0
        ;;
esac

case "$BASEBAND" in
    mdm|mdm2) ;;
    *)
        set_state non_mdm_ready "baseband=$BASEBAND"
        set_prop vendor.radio.sm8250_modem_stage amss_ready
        set_prop vendor.radio.fx3_modem_stage amss_ready
        set_prop vendor.radio.sm8250_modem_ready 1
        set_prop vendor.radio.fx3_modem_ready 1
        exit 0
        ;;
esac

set_state init "device=$DEVICE model=$MODEL baseband=$BASEBAND"

# 2. Wait for ESOC + MHI PCI controller module (supports both native mhi_pci_generic and KSU fx3_mhi_pci)
i=0
while [ "$i" -lt 30 ]; do
    if check_esoc_mhi_loaded; then
        break
    fi
    sleep 1
    i=$((i + 1))
done
T_ESOC=$(elapsed_s)
if ! check_esoc_mhi_loaded; then
    set_state esoc_timeout "esoc=$ESOC_MOD shim=$SHIM_MOD subsys=$SUBSYS_NAME mhi=$MHI_PCI_MOD"
    set_prop vendor.radio.sm8250_modem_summary "err=esoc_timeout mhi=$MHI_PCI_MOD t=$T_ESOC"
    log_w "ESOC/MHI module readiness timeout after 30s"
    exit 1
fi
set_state esoc_ready "mhi=$MHI_PCI_MOD subsys=$SUBSYS_NAME"

# 3. Ensure premature qcrild stays stopped while framework/dependencies settle (legacy + unified triggers)
set_prop vendor.radio.sm8250_modem_stage waiting_amss
set_prop vendor.radio.fx3_modem_stage waiting_amss

# 4. Wait for peripheral manager / helper / QRTR / TFTP dependencies
i=0
while [ "$i" -lt 60 ]; do
    if check_pm_deps; then
        break
    fi
    sleep 1
    i=$((i + 1))
done
T_PM=$(elapsed_s)
set_prop vendor.radio.sm8250_modem_deps "pm=$DEP_PM,px=$DEP_PX,mdm=$DEP_MDM,qrtr=$DEP_QRTR,tftp=$DEP_TFTP,t=$T_PM"
if ! check_pm_deps; then
    log_w "PM dependency wait incomplete at ${T_PM}s (pm=$DEP_PM px=$DEP_PX mdm=$DEP_MDM qrtr=$DEP_QRTR tftp=$DEP_TFTP); continuing cautiously"
else
    set_state pm_ready "deps=ok t=$T_PM"
fi

# 5. Phase 5A safety gate: keep sys.boot_completed=1 until Phase 5B root-causes early qcrild lock
set_state waiting_boot_completed "boot=$($GP sys.boot_completed)"
i=0
while [ "$i" -lt 150 ]; do
    if [ "$($GP sys.boot_completed)" = "1" ]; then
        break
    fi
    sleep 1
    i=$((i + 1))
done
T_BOOT=$(elapsed_s)

# Configurable settle window (default 5s to match proven baseline; overridable for 5A timing probes)
SETTLE_S=$($GP persist.vendor.radio.sm8250_settle_s)
case "$SETTLE_S" in
    0|1|2|3|4|5|6|7|8|9|10) ;;
    *) SETTLE_S=5 ;;
esac
if [ "$SETTLE_S" -gt 0 ]; then
    log_i "boot_completed at +${T_BOOT}s; settling ${SETTLE_S}s"
    sleep "$SETTLE_S"
fi

# 6. Allow QCRIL to start and cast its ESOC_PWR_ON vote via per_proxy
set_state qcril_starting "settle=${SETTLE_S}s"
set_prop vendor.radio.sm8250_modem_stage requesting_start
set_prop vendor.radio.fx3_modem_stage requesting_start
set_prop vendor.radio.sm8250_modem_start 1
set_prop vendor.radio.fx3_modem_start 1

# 7. Observe real AMSS multi-channel readiness (replaces any-non-SAHARA + blind sleep 3)
i=0
AMSS_OK=0
while [ "$i" -lt 90 ]; do
    if scan_amss_channels; then
        AMSS_OK=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
T_MHI=$(elapsed_s)

if [ "$AMSS_OK" != "1" ]; then
    set_state amss_timeout "rproc3=$RPROC3_STATE subsys0=$SUBSYS0_STATE mhi_cnt=$MHI_CNT ipcr=$HAS_IPCR ip_hw0=$HAS_IP_HW0 ctl=$HAS_RMNET_CTL efs=$HAS_EFS sahara=$HAS_SAHARA"
    set_prop vendor.radio.sm8250_modem_stage amss_timeout
    set_prop vendor.radio.fx3_modem_stage amss_timeout
    set_prop vendor.radio.sm8250_modem_summary "err=amss_timeout cnt=$MHI_CNT ipcr=$HAS_IPCR t=$T_MHI"
    log_w "AMSS readiness timeout after 90s"
    exit 1
fi

# Wait briefly (up to 10s) for rmnet_mhi0 netdev creation if still registering
j=0
while [ "$HAS_RMNET_MHI0" != "1" ] && [ "$j" -lt 10 ]; do
    sleep 1
    [ -d /sys/class/net/rmnet_mhi0 ] && HAS_RMNET_MHI0=1
    j=$((j + 1))
done
set_state mhi_mission "cnt=$MHI_CNT ipcr=$HAS_IPCR ip_hw0=$HAS_IP_HW0 ctl=$HAS_RMNET_CTL efs=$HAS_EFS net=$HAS_RMNET_MHI0"

# 8. Observe QCRIL pre-init lock release (vendor.radio.qcril_pre_init_lock_held == 0)
LOCK_OK=0
LOCK_VAL=""
i=0
while [ "$i" -lt 30 ]; do
    LOCK_VAL=$($GP vendor.radio.qcril_pre_init_lock_held)
    QCRILD_SVC=$($GP init.svc.vendor.qcrild)
    if [ "$QCRILD_SVC" = "running" ] && [ "$LOCK_VAL" = "0" ]; then
        LOCK_OK=1
        break
    fi
    sleep 1
    i=$((i + 1))
done
T_LOCK=$(elapsed_s)

if [ "$LOCK_OK" = "1" ]; then
    set_state qcril_ready "qcrild=$QCRILD_SVC lock=$LOCK_VAL t=$T_LOCK"
else
    log_w "qcril_pre_init_lock_held did not clear to 0 within 30s (qcrild=$QCRILD_SVC lock='$LOCK_VAL')"
    set_state qcril_lock_timeout "qcrild=$QCRILD_SVC lock=$LOCK_VAL"
    set_prop vendor.radio.sm8250_modem_summary "err=qcril_lock lock=$LOCK_VAL cnt=$MHI_CNT net=$HAS_RMNET_MHI0 t=$T_LOCK"
    # Keep legacy modem_ready unset so anomaly is visible in verification; qcrild remains running for forensics.
    exit 1
fi

# 9. Announce full radio readiness and start IMS RTP daemon via init triggers
T_TOTAL=$(elapsed_s)
set_prop vendor.radio.sm8250_modem_summary "ok mhi=$MHI_CNT net=$HAS_RMNET_MHI0 lock=0 t=$T_ESOC/$T_PM/$T_BOOT/$T_MHI/$T_TOTAL"
set_prop vendor.radio.sm8250_modem_stage amss_ready
set_prop vendor.radio.fx3_modem_stage amss_ready
set_prop vendor.radio.sm8250_modem_ready 1
set_prop vendor.radio.fx3_modem_ready 1
set_state radio_ready "mhi=$MHI_CNT net=$HAS_RMNET_MHI0 total=${T_TOTAL}s"
exit 0
