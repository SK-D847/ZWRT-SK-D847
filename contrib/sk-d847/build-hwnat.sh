#!/bin/bash
set -eo pipefail
case "${D847_BRIDGE_PROFILE:-stock}" in
  stock) ;;
  split|direct|oem-rx)
    if [ "${D847_IDM:-0}" != 1 ] || [ "${D847_L2_PROBE:-0}" != 1 ] ||
       [ "${D847_RX_BATCH:-0}" != 1 ] || [ "${D847_RESCUE:-0}" = 1 ] ||
       [ "${D847_OEM_IDM:-0}" != 0 ]; then
      echo "Bridge profiles require IDM, L2_PROBE, RX_BATCH and standard rings on a non-rescue build" >&2
      exit 2
    fi ;;
  *) echo "D847_BRIDGE_PROFILE must be stock, split, direct or oem-rx" >&2; exit 2 ;;
esac
case "${D847_OEM_IDM:-0}" in
  0) ;;
  1)
    if [ "${D847_IDM:-0}" != 1 ] || [ "${D847_RESCUE:-0}" = 1 ]; then
      echo "D847_OEM_IDM requires D847_IDM=1 and a non-rescue build" >&2
      exit 2
    fi ;;
  *) echo "D847_OEM_IDM must be 0 or 1" >&2; exit 2 ;;
esac
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
mkdir -p eth-test
cd eth-test
if test -f drivers/net/ethernet/zte/zx279131-eth.c
then mv drivers/net/ethernet/zte/zx279131-eth.c prev.c
fi
patch -p1 < /zwrt/target/linux/zx279131/patches-7.3/450*
patch -p1 < /out/d847-pp-integration.patch
if [ "${D847_IDM:-0}" = 1 ]; then
  patch -F0 -p1 < /out/idm-driver.patch
  cp /out/idm-*.h ../linux-7.3.10/drivers/net/ethernet/zte/
  if [ "${D847_OEM_IDM:-0}" = 1 ]; then
    printf '#define D847_OEM_IDM 1\n' | cat - /out/idm-types.h > ../linux-7.3.10/drivers/net/ethernet/zte/idm-types.h
  fi
fi
if [ "${D847_TX_FAST:-0}" = 1 ]; then
  patch -F0 -p1 < /out/d847-tx-fast.patch
fi
if [ "${D847_L2_PROBE:-0}" = 1 ]; then
  test "${D847_IDM:-0}" = 1
  patch -F0 -p1 < /out/d847-l2-probe.patch
fi
if [ "${D847_RX_BATCH:-0}" = 1 ]; then
  patch -F0 -p1 < /out/d847-rx-batch.patch
fi
cp /out/d847-hwnat.h ../linux-7.3.10/drivers/net/ethernet/zte/d847-pp.h
if [ "${D847_DUALSTACK:-0}" = 1 ]; then
  test "${D847_IDM:-0}" = 1
  sed -i '1i#define D847_DUALSTACK 1' ../linux-7.3.10/drivers/net/ethernet/zte/d847-pp.h
fi
cp drivers/net/ethernet/zte/zx279131-eth.c ../linux-7.3.10/drivers/net/ethernet/zte/
cd ..
if [ "${D847_IDM:-0}" = 1 ]; then
  patch -d linux-7.3.10 -p1 -F0 < /out/idm-ft.patch
  bridge_patch=
  restore_patches() {
    local status=$?
    if [ -n "$bridge_patch" ]; then
      patch -R -f -d linux-7.3.10 -p1 -F0 < "$bridge_patch" || status=1
    fi
    patch -R -f -d linux-7.3.10 -p1 -F0 < /out/idm-ft.patch || status=1
    exit "$status"
  }
  trap restore_patches EXIT
  case "${D847_BRIDGE_PROFILE:-stock}" in
    direct) profile_patch=/out/d847-bridge-direct.patch ;;
    oem-rx) profile_patch=/out/d847-oem-rx.patch ;;
    *) profile_patch= ;;
  esac
  if [ -n "$profile_patch" ]; then
    patch --dry-run -f -d linux-7.3.10 -p1 -F0 < "$profile_patch"
    patch -f --no-backup-if-mismatch -d linux-7.3.10 -p1 -F0 < "$profile_patch"
    bridge_patch=$profile_patch
  fi
fi
make -C linux-7.3.10 -j6 Image 2>&1 | tee eth.log | tail -7
D847_HWNAT=1 bash /out/pack-radio.sh
