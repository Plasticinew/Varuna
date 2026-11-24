#!/bin/bash
set -euo pipefail

NO_REBOOT="${NO_REBOOT:-0}"
if [ "${1:-}" = "--no-reboot" ]; then
    NO_REBOOT=1
fi

sudo DEBIAN_FRONTEND=noninteractive apt-get update
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y \
    libvirt-clients qemu qemu-kvm libvirt-daemon-system bridge-utils cmake \
    dpatch chrpath graphviz libnl-route-3-dev libnl-3-dev gfortran tcl quilt \
    swig libgfortran4 libnl-route-3-200 tk unzip wget

wget -O master.zip https://github.com/redis/hiredis/archive/master.zip
rm -rf hiredis-master
unzip -q -o master.zip
pushd hiredis-master
make -j"$(nproc)" dynamic static pkgconfig
sudo make install
sudo mkdir -p /usr/lib/hiredis /usr/include/hiredis
sudo cp -a /usr/local/lib/libhiredis.so* /usr/lib/hiredis/
sudo cp -a /usr/local/include/hiredis/* /usr/include/hiredis/
sudo ldconfig
popd
rm -rf hiredis-master master.zip

OFED_DIR="MLNX_OFED_LINUX-5.4-1.0.3.0-ubuntu20.04-x86_64"
OFED_TGZ="${OFED_DIR}.tgz"
wget -O "${OFED_TGZ}" "https://content.mellanox.com/ofed/MLNX_OFED-5.4-1.0.3.0/${OFED_TGZ}"
rm -rf "${OFED_DIR}"
tar -zxvf "${OFED_TGZ}"
pushd "${OFED_DIR}"
sudo DEBIAN_FRONTEND=noninteractive ./mlnxofedinstall --force
popd
sudo rm -rf "${OFED_DIR}" "${OFED_TGZ}"

if ! grep -q "iommu=pt" /etc/default/grub; then
    sudo sed -i 's/GRUB_CMDLINE_LINUX_DEFAULT="/GRUB_CMDLINE_LINUX_DEFAULT="iommu=pt /' /etc/default/grub
    sudo sed -i 's/iommu=pt "/iommu=pt"/' /etc/default/grub
fi

sudo grub-mkconfig -o /boot/grub/grub.cfg

if [ "${NO_REBOOT}" != "1" ]; then
    sudo reboot
fi
