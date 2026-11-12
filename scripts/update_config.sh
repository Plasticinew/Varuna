#!/bin/bash

sudo mst start

# Two ConnectX-5 cards. pciconf0.1 / pciconf1.1 are the second PCI functions
# of these cards and share the same configuration.
sudo mlxconfig -d /dev/mst/mt4119_pciconf0 -y set KEEP_ETH_LINK_UP_P1=0 KEEP_ETH_LINK_UP_P2=0
sudo mlxconfig -d /dev/mst/mt4119_pciconf1 -y set KEEP_ETH_LINK_UP_P1=0 KEEP_ETH_LINK_UP_P2=0

