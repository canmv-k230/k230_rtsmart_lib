/* Userspace ioctl numbers; checked against the kernel UAPI by tests/host/ota_abi_test.c. */
#pragma once

#define K230_OTA_IOC_GET_INFO       0x4F01
#define K230_OTA_IOC_BEGIN          0x4F02
#define K230_OTA_IOC_ABORT          0x4F03
#define K230_OTA_IOC_VERIFY_COMMIT  0x4F04
#define K230_OTA_IOC_CONFIRM_BOOT   0x4F05
#define K230_OTA_IOC_ROLLBACK       0x4F06
#define K230_OTA_IOC_GET_PROGRESS   0x4F07
#define K230_OTA_IOC_SET_PUBKEY     0x4F08
#define K230_OTA_IOC_REBOOT         0x4F09
#define K230_OTA_IOC_FS_LOCK        0x4F0A
#define K230_OTA_IOC_FS_UNLOCK      0x4F0B
#define K230_OTA_IOC_FS_REVERT_DONE 0x4F0C
