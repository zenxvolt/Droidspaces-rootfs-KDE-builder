#!/system/bin/sh
# Droidspaces takes this rootfs for a sysvinit system and asks it to power off
# by writing a request to the FIFO /run/initctl. Without the FIFO it sends
# SIGPWR, which Android's init does not handle, and kills the container after
# 15 seconds with /data still in use. Any request here means "power off".
fifo=/run/initctl
rm -f "$fifo"
mkfifo -m 0600 "$fifo" || exit 1
# Open for reading and writing: Droidspaces opens the FIFO without waiting, so
# a reader must always be there.
exec 3<>"$fifo"
# One struct init_request (initreq.h).
head -c 384 <&3 >/dev/null
log -p i -t ds-initctl "Droidspaces asked Android to power off"
setprop sys.powerctl shutdown
