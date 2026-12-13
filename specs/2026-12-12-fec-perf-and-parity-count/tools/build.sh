#!/bin/sh
# Build the RS encoder benchmark for each SoC: the bench and the shipped
# encoder at the project's -Os, plus the shipped encoder at -O2
# -funroll-loops.  Needs the toolchains (make toolchain toolchain-maruko
# toolchain-cv610).  Binaries are static: copy one to the camera and run it.
set -e
B=$(cd "$(dirname "$0")" && pwd)
W=$(cd "$B/../../.." && pwd)
O=${OUT:-$W/out/rs_bench}
T=$W/toolchain
mkdir -p "$O"
build() { # name cc extra-flags
	"$2" -std=c99 -Wall -Wextra -Os $3 -I"$W/include" -c "$W/src/rs_fec.c" \
		-o "$O/rs_os_$1.o"
	"$2" -std=c99 -Wall -Wextra -O2 -funroll-loops $3 -I"$W/include" \
		-Drs_fec_encode=rs_fec_encode_o2 -c "$W/src/rs_fec.c" \
		-o "$O/rs_o2_$1.o"
	"$2" -std=c99 -Wall -Wextra -Os $3 -I"$W/include" -static \
		"$B/rs_bench.c" "$O/rs_os_$1.o" "$O/rs_o2_$1.o" -lpthread \
		-o "$O/rs_bench_$1"
	echo "built $O/rs_bench_$1"
}
build star6e "$T/toolchain.sigmastar-infinity6e/bin/arm-openipc-linux-gnueabihf-gcc" \
	"-mfpu=neon-vfpv4 -mfloat-abi=hard"
build maruko "$T/toolchain.sigmastar-infinity6c/bin/arm-openipc-linux-musleabihf-gcc" ""
build cv610 "$T/toolchain.hisilicon-hi3516cv6xx/bin/arm-openipc-linux-musleabi-gcc" ""
build host "${HOST_CC:-cc}" ""
