/*
 * MHI2Q W33: MFi authentication coprocessor register-model contract.
 *
 * Derived from factory firmware libNmeVfs.so (cinemo, sha256 7cb70418...) and
 * mediaconnector (sha256 0835732a...).  Addresses/PCs and claim classes are in
 * docs/work-notes/W33/findings.md and evidence/work-packages/W33/.
 *
 * Transport (h2, EXTRACTED from mediaconnector): the coprocessor is NOT on a
 * GSBI/QUP bus.  Chain: USB -> 0424:4502 hub port 3 -> 0424:2530 vendor
 * function (interface 0, class ff/ff/ff) -> vendor EP0 I2C pass-through ->
 * I2C slave 0x11 (7-bit).  /dev/i2c8 is a resource manager of the guest
 * mediaconnector; its CI2CHelper accepts only
 *   DCMD_I2C_SEND     0x80100505  (i2c_send_t,     16 B header)
 *   DCMD_I2C_RECV     0xC0100506  (i2c_recv_t,     16 B header)
 *   DCMD_I2C_SENDRECV 0xC0140507  (i2c_sendrecv_t, 20 B header)
 * with the slave address inline in the header; SET_BUS_SPEED 0x80040502 is
 * answered EOK without bus action, LOCK/UNLOCK serialize clients, every other
 * dcmd (DCMD_I2C_SET_SLAVE_ADDR 0x80080501 used by i2cdbgr included) gets
 * MsgError(EIO).
 *
 * libNmeVfs NmeAuthI2CIOQnx register access (EXTRACTED):
 *   write reg R, n data bytes: DCMD_I2C_SEND [R, data...] (n >= 1)
 *   read  reg R, n bytes:      DCMD_I2C_SENDRECV send=[R] recv=0,
 *                              then DCMD_I2C_RECV n
 *   each devctl retried on EIO/EBUSY, 2 ms apart.
 */
#ifndef HW_MHI2Q_W33_MFI_COPROC_REGISTERS_H
#define HW_MHI2Q_W33_MFI_COPROC_REGISTERS_H

/* I2C slave identity (dio_manager.json / media.json; mediaconnector -map) */
#define MFI_I2C_ADDR            0x11    /* 17 decimal, 7-bit */
#define MFI_I2C_ADDR_ALT        0x10    /* second -map entry, SMSC eval board */

/* Register blocks.  Access as used by the factory clients. */
#define MFI_REG_DEVICE_VERSION      0x00  /* R, 1 */
#define MFI_REG_FIRMWARE_VERSION    0x01  /* R, 1 */
#define MFI_REG_PROTOCOL_MAJOR      0x02  /* R, 1 */
#define MFI_REG_PROTOCOL_MINOR      0x03  /* R, 1 */
#define MFI_REG_DEVICE_ID           0x04  /* R, 4 (NOT single byte) */
#define MFI_REG_ERROR_CODE          0x05  /* R, 1, read after failed status */
#define MFI_REG_STATUS_COMMAND      0x10  /* RW, 1 */
#define MFI_REG_SIGNATURE_LENGTH    0x11  /* RW, 2 BE: host writes 0x0080 before
                                             the command, reads it after */
#define MFI_REG_SIGNATURE_DATA      0x12  /* R, n */
#define MFI_REG_CHALLENGE_LENGTH    0x20  /* W, 2 BE */
#define MFI_REG_CHALLENGE_DATA      0x21  /* W, n */
#define MFI_REG_CERT_LENGTH         0x30  /* R, 2 BE */
#define MFI_REG_CERT_DATA           0x31  /* R, 128-byte pages 0x31, 0x32, ... */

#define MFI_CMD_SIGN                0x01  /* written to 0x10 */
#define MFI_STATUS_NO_RESULT        0x00  /* polled every 20 ms, no limit */
#define MFI_STATUS_SIGN_OK          0x10  /* only success value the client accepts */
#define MFI_STATUS_ERROR            0x80  /* RECONSTRUCTED (legacy mfi.rs bit test) */
#define MFI_CERT_PAGE               128

/* Factory sign sequence (libNmeVfs 0x18f588, PCs of the IO calls):
 *   W 0x20 [len_hi len_lo]            0x18f60c
 *   W 0x21 challenge                  0x18f67c
 *   W 0x11 [0x00 0x80]                0x18f6d4
 *   W 0x10 0x01                       0x18f708
 *   sleep 20 ms; R 0x10 (1) while 0   0x18f780 / 0x18f7a0
 *   != 0x10 -> R 0x05 (1)             0x18f884
 *   R 0x11 (2 BE), R 0x12 (len)       0x18f8c8 / 0x18f914
 * Initialize: R 0x00,0x01,0x02,0x03 (1 each), R 0x04 (4)   0x18f300..0x18f3a4
 * Certificate: R 0x30 (2 BE), R 0x31+k min(rest,128)       0x18fb78 / 0x18fc50
 * mediaconnector runI2CTest (0x10e928, only for an unrecognized bridge type):
 * internal passThroughSendReceive send=[0x00] recv=8 per -map address until
 * one succeeds; the hit becomes the wire address for both -map entries. */

#endif /* HW_MHI2Q_W33_MFI_COPROC_REGISTERS_H */
