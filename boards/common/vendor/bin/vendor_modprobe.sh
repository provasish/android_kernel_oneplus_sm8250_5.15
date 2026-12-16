#!/vendor/bin/sh
# Allow vendor 5.15 module loading across any 5.15.x kernel build while
# remaining a safe no-op if the device boots back into stock 4.19.
read -r linux label release rest < /proc/version || exit 1
case "$linux $label $release" in
    'Linux version 5.15.'*)
        exec /vendor/bin/modprobe "$@"
        ;;
esac
exit 0
