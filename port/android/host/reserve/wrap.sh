#!/system/bin/sh
# The armeabi-v7a build's wrapper (port/android/README.md, "32-bit devices").
# Android runs it in place of forking a debuggable app's process from the
# zygote, with the command of the new process as its arguments. It starts
# that process with libhaloreserve.so loaded first, which reserves the
# addresses the game needs at 0x80000000 while they are still free
# (port/android/host/reserve/halo_reserve.c).
here="${0%/*}"
if [ -n "$LD_PRELOAD" ]; then
	LD_PRELOAD="$here/libhaloreserve.so:$LD_PRELOAD"
else
	LD_PRELOAD="$here/libhaloreserve.so"
fi
export LD_PRELOAD
exec "$@"
