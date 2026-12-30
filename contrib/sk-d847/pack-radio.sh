#!/bin/bash
set -euo pipefail
src=/zwrt/target/linux/zx279131
kernel=linux-7.3.10
board=zx279131-skyworth-sk-d847
out=sk-d847-lan1-debug.itb
export ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-
cp "$src/files/arch/arm64/boot/dts/zte/$board.dts" "$kernel/arch/arm64/boot/dts/zte/"
if [ "${D847_IDM:-0}" = 1 ]; then
  patch -F0 "$kernel/arch/arm64/boot/dts/zte/$board.dts" < /out/idm-irq.patch
fi
if [ "${D847_NAND:-0}" = 1 ]; then
  sed -i '/partition@5c00000 {/,/partition@fc00000 {/c\
            partition@5c00000 { label = "d847-data"; reg = <0x05c00000 0x09000000>; };\
            partition@ec00000 { label = "oem-backup"; reg = <0x0ec00000 0x01000000>; read-only; };\
            partition@fc00000 {' "$kernel/arch/arm64/boot/dts/zte/$board.dts"
fi
if [ "${D847_EXPAND:-0}" = 1 ]; then
  test "${D847_NAND:-0}" = 1
  sed -i '/partition@200000 {/,/partition@4200000 {/c\
            partition@200000 { label = "kernel0"; reg = <0x00200000 0x01800000>; read-only; };\
            partition@1a00000 { label = "d847-extra"; reg = <0x01a00000 0x02800000>; };\
            partition@4200000 {' "$kernel/arch/arm64/boot/dts/zte/$board.dts"
  mkdir -p join
  cp /out/join/{Makefile,d847_join.c} join/
  make -C "$kernel" M="$PWD/join" modules
fi
make -C "$kernel" "zte/$board.dtb"
mkdir -p omci
cp -a /zwrt/package/zx279131/zx279131-omci1/src/. omci/
make -C "$kernel" M="$PWD/omci" modules
mkdir -p radio-root
rsync -a --delete radio-base/ radio-root/
cp -a overlay/. "$src/base-files/." /zwrt/package/zx279131/zx279131-pon-tools/files/. /zwrt/package/zx279131/luci-app-zx279131-pon/root/. radio-root/
bash /out/install-luci.sh "$PWD/radio-root"
cp -a uplink/root/. radio-root/
ln -sfn ../init.d/d847-uplink radio-root/etc/rc.d/S17d847-uplink
if [ "${D847_L2_PROBE:-0}" = 1 ] && [ "${D847_RX_BATCH:-0}" = 1 ] && [ "${D847_RESCUE:-0}" != 1 ]; then
  install -m755 /out/d847-bridge-accel radio-root/etc/init.d/d847-bridge-accel
  ln -sfn ../init.d/d847-bridge-accel radio-root/etc/rc.d/S99d847-bridge-accel
fi
bash /out/install-d847-mesh.sh "$PWD/radio-root"
case "${D847_BRIDGE_PROFILE:-stock}" in
  split)
    test "${D847_RESCUE:-0}" != 1
    patch -f --no-backup-if-mismatch -F0 -d radio-root -p1 < /out/d847-bridge-split.patch
    ;;
esac
panel=/zwrt/package/zx279131/d847-panel
mkdir -p panel-keys radio-root/lib/modules/7.3.10 full-wpad
cp "$panel"/src/{Makefile,d847_keys.c} panel-keys/
make -C "$kernel" M="$PWD/panel-keys" modules
install -m644 panel-keys/d847_keys.ko radio-root/lib/modules/7.3.10/
cp -a "$panel/files/." radio-root/
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -Werror -s "$panel/src/panel.c" -o radio-root/usr/sbin/d847-panel
ln -sfn ../init.d/d847-panel radio-root/etc/rc.d/S98d847-panel
apk=/build/ow/staging_dir/host/bin/apk
"$apk" --keys-dir "$PWD/keys/etc/apk/keys" --repositories-file /dev/null --repository /out/radio-apks/packages.adb --arch aarch64_cortex-a53 fetch --output verified wpad-openssl
wpad_dir=$(mktemp -d)
"$apk" --allow-untrusted extract --destination "$wpad_dir" verified/wpad-openssl-*.apk
install -m755 "$wpad_dir/usr/sbin/wpad" radio-root/usr/sbin/wpad
rm -rf "$wpad_dir"
sed -i "s/hostname='ImmortalWrt'/hostname='zwrt'/" radio-root/bin/config_generate
grep -q "hostname='zwrt'" radio-root/bin/config_generate
install -m755 /out/95-d847-lan1 radio-root/etc/uci-defaults/
if [ "${D847_HWNAT:-0}" = 1 ]; then
  out=sk-d847-lan1-hwnat.itb
  patch -d radio-root -p1 < /out/d847-fw4-ge.patch
  if [ "${D847_IDM:-0}" = 1 ]; then
    out=sk-d847-lan1-idm.itb
    if [ "${D847_DUALSTACK:-0}" = 1 ]; then
      out=sk-d847-lan1-dualstack-luci.itb
      mkdir -p roam
      cp /out/idm-live/{Makefile,d847_roam.c} roam/
      make -C "$kernel" M="$PWD/roam" d847_roam.ko
      install -Dm644 roam/d847_roam.ko radio-root/lib/modules/7.3.10/d847_roam.ko
      install -Dm644 /out/94-d847-roam radio-root/etc/modules.d/94-d847-roam
      patch -F0 -d radio-root -p1 < /out/d847-he160.patch
      cp -a lan6/. radio-root/
      test -x radio-root/usr/sbin/odhcp6c
      test -x radio-root/usr/sbin/odhcpd
      ln -sfn ../init.d/odhcpd radio-root/etc/rc.d/S35odhcpd
      install -Dm755 /out/97-d847-dualstack radio-root/etc/uci-defaults/97-d847-dualstack
    fi
    install -Dm755 /out/98-d847-idm radio-root/etc/hotplug.d/net/98-d847-idm
    mkdir -p flowstats
    cp /out/flowstats/{Makefile,d847_flowstats.c} flowstats/
    make -C "$kernel" M="$PWD/flowstats" modules
    install -Dm644 flowstats/d847_flowstats.ko radio-root/lib/modules/7.3.10/d847_flowstats.ko
    install -Dm644 /out/95-d847-flowstats radio-root/etc/modules.d/95-d847-flowstats
  fi
  install -m755 /out/96-d847-hwnat radio-root/etc/uci-defaults/
fi
if ! grep -q '^dnsmasq:' radio-root/etc/group; then
  ! grep -q '^[^:]*:[^:]*:453:' radio-root/etc/group || exit 1
  printf '%s\n' 'dnsmasq:x:453:' >> radio-root/etc/group
fi
if ! grep -q '^dnsmasq:' radio-root/etc/passwd; then
  ! grep -q '^[^:]*:[^:]*:453:' radio-root/etc/passwd || exit 1
  printf '%s\n' 'dnsmasq:x:453:453:dnsmasq:/var/run/dnsmasq:/bin/false' >> radio-root/etc/passwd
  printf '%s\n' 'dnsmasq:!:0:0:99999:7:::' >> radio-root/etc/shadow
fi
ln -sfn ../init.d/firewall radio-root/etc/rc.d/S19firewall
ln -sfn ../init.d/dnsmasq radio-root/etc/rc.d/S19dnsmasq
cp zte-wlan-caldata radio-root/usr/sbin/
mkdir -p radio-root/{lib/firmware/mediatek,lib/modules/7.3.10,etc/modules.d,etc/modules-boot.d,dev/pts}
cp mt76/firmware/mt7916_{rom_patch,wa,wm}.bin radio-root/lib/firmware/mediatek/
cp wireless-regdb-*/regulatory.db{,.p7s} radio-root/lib/firmware/
find "$kernel/drivers/net" omci -name '*.ko' -exec cp {} radio-root/lib/modules/7.3.10/ \;
aarch64-linux-gnu-strip --strip-debug radio-root/lib/modules/7.3.10/*.ko
(
  cd radio-root
  chmod +x etc/init.d/zx279131-pon etc/board.d/0* etc/uci-defaults/*zx279131* etc/uci-defaults/96-sk-d847-pon
  ln -sfn /usr/libexec/tc-full sbin/tc
  ln -sfn ../init.d/zx279131-smp etc/rc.d/S99zx279131-smp
  ln -sfn ../init.d/wpad etc/rc.d/S19wpad
  ln -sfn ../init.d/zx279131-pon etc/rc.d/S19zx279131-pon
  for module in mt76 mt76-connac-lib mt7915e zx279131-pon omci1; do test -s lib/modules/7.3.10/$module.ko; done
  install -m755 /out/radio-start etc/init.d/d847-radio
  ln -sfn ../init.d/d847-radio etc/rc.d/S18d847-radio
  if [ "${D847_NAND:-0}" = 1 ]; then
    aarch64-linux-gnu-gcc -Wall -Werror -Os -static -s /out/d847-ubi.c -o sbin/d847-ubi
    mv sbin/init sbin/init.real
    ln -s /init sbin/init
    install -m755 /out/d847-init init
    if [ "${D847_EXPAND:-0}" = 1 ]; then
      install -m644 ../join/d847_join.ko sbin/d847_join.ko
      if [ "${D847_RESCUE:-0}" = 1 ]; then
        sed -i 's/^ready=1$/ready=0/' init
      fi
    fi
  fi
  find . -print0 | LC_ALL=C sort -z | cpio --null -o -H newc --owner=0:0 > ../radio.cpio
)
"$kernel/usr/gen_init_cpio" "$kernel/usr/default_cpio_list" > devices.cpio
cat devices.cpio radio.cpio | gzip -n -6 > root.cpio.gz
gzip -n -6 < "$kernel/arch/arm64/boot/Image" > Image.gz
cp "$kernel/arch/arm64/boot/dts/zte/$board.dtb" radio.dtb
/zwrt/scripts/mkits.sh -A arm64 -C gzip -a 0x80200000 -e 0x80200000 \
  -c config-1 -v 7.3.10 -k Image.gz -D "Skyworth SK-D847 Wi-Fi and PON" -d radio.dtb \
  -i root.cpio.gz -o radio.its
sed -e 's/#address-cells = <1>/#address-cells = <2>/' \
    -e 's/load = <0x80200000>/load = <0x0 0x80200000>/' \
    -e 's/entry = <0x80200000>/entry = <0x0 0x80200000>/' radio.its > radio64.its
if [ "${D847_NAND:-0}" = 1 ]; then out=sk-d847-nand.itb; fi
if [ "${D847_EXPAND:-0}" = 1 ]; then out=sk-d847-184-bridge-mesh.itb; fi
if [ "${D847_RX_BATCH:-0}" = 1 ]; then out="${out%.itb}-rx-batch.itb"; fi
if [ "${D847_TX_FAST:-0}" = 1 ]; then out="${out%.itb}-tx-fast.itb"; fi
if [ "${D847_L2_PROBE:-0}" = 1 ]; then out="${out%.itb}-l2-mtu-auto.itb"; fi
if [ "${D847_RESCUE:-0}" = 1 ]; then out=sk-d847-184-rescue.itb; fi
if [ "${D847_OEM_IDM:-0}" = 1 ]; then out="${out%.itb}-oem-idm.itb"; fi
case "${D847_BRIDGE_PROFILE:-stock}" in
  split|direct|oem-rx) out="${out%.itb}-${D847_BRIDGE_PROFILE}.itb" ;;
esac
mkimage -f radio64.its "$out"
if [ "${D847_EXPAND:-0}" = 1 ]; then test "$(stat -c%s "$out")" -le 25165344; fi
test "$(fdtget -tx "$out" /images/kernel-1 load)" = "0 80200000"
test "$(fdtget -tx "$out" /images/kernel-1 entry)" = "0 80200000"
cp "$out" radio.dtb /out/
cp "$kernel/.config" /out/radio-kernel.config
sha256sum "$out"
