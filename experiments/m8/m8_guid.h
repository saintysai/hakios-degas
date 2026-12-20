// Lab-only UEFI configuration table GUID and control message for M8 QEMU tests.
#ifndef M8_GUID_H
#define M8_GUID_H
#include <Uefi.h>

#define HAKIOS_M8_DTB_LAB_GUID \
    { 0x8b4c9d21u, 0x7e42u, 0x4a19u, { 0x91u, 0x3eu, 0x5cu, 0x84u, 0x20u, 0xd8u, 0x1au, 0x08u } }

#define HAKIOS_M8_OPT_MAGIC 0x384d4b48u

enum m8_rx_mode {
    M8_RX_NORMAL = 0,
    M8_RX_FORCE_ABORT = 1,
    M8_RX_EXPECT_ABSENT = 2,
};

struct m8_options {
    UINT32 magic;
    UINT32 mode;
};
#endif
