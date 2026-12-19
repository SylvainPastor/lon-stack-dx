/*
 * lon_sim_proto.h
 *
 * Copyright (c) 2026 Sylvain Pastor
 * SPDX-License-Identifier: MIT
 * See LICENSE file for details.
 *
 * Title:   LON Virtual Channel Protocol
 * Purpose: Defines the messages exchanged between a simulated LON node
 *          (lon_sim_link.c) and the virtual channel hub (lon_sim_hub.c).
 * Notes:   The transport is a Unix domain socket of type SOCK_SEQPACKET:
 *          message boundaries are preserved and the hub is notified when
 *          a node disconnects.  Every message starts with a one-byte type.
 *
 *            HELLO (node -> hub, once after connect):
 *              type (1) | version (1) | unique ID (6)
 *            FRAME (node -> hub -> other nodes):
 *              type (1) | LPDU (header (1) + NPDU + CRC (2))
 *
 *          The hub forwards every FRAME to all connected nodes except the
 *          sender, emulating a shared LON channel.  This header is
 *          self-contained so that the hub does not depend on the stack.
 */

#if !defined(_LON_SIM_PROTO_H)
#define _LON_SIM_PROTO_H

#include <stddef.h>
#include <stdint.h>

// Protocol version carried in the HELLO message
#define LON_SIM_PROTO_VERSION 1

// Default path of the hub socket
#define LON_SIM_DEFAULT_SOCKET "/tmp/lon-sim-hub.sock"

// Environment variable overriding the hub socket path (node and hub)
#define LON_SIM_SOCKET_ENV "LON_SIM_SOCKET"

// Environment variable providing the node unique (Neuron) ID, for example
// "01:02:03:04:05:06" or "010203040506"
#define LON_SIM_NEURON_ID_ENV "LON_SIM_NEURON_ID"

// Length of a unique (Neuron) ID
#define LON_SIM_UID_LEN 6

// LPDU size limits: 1-byte header + NPDU + 2-byte CRC; the NPDU must hold
// at least one byte, and the LPDU length must fit the 8-bit short PDU length
// of a LON NI frame
#define LON_SIM_MIN_LPDU_LEN 4
#define LON_SIM_MAX_LPDU_LEN 255

// Largest message on the socket (type byte + LPDU)
#define LON_SIM_MAX_MSG_LEN (1 + LON_SIM_MAX_LPDU_LEN)

// Message types
typedef enum {
    LON_SIM_MSG_HELLO = 0x01,  // Node announces itself
    LON_SIM_MSG_FRAME = 0x02,  // LPDU sent on the virtual channel
} LonSimMsgType;

// HELLO message length
#define LON_SIM_HELLO_LEN (2 + LON_SIM_UID_LEN)

/*
 * Computes the CRC of an LPDU (header + NPDU).
 * Parameters:
 *   data: LPDU bytes, CRC excluded
 *   len: number of bytes
 * Returns:
 *   The 16-bit CRC
 * Notes:
 *   CRC-16/CCITT (polynomial 0x1021, initial value 0xFFFF, result
 *   complemented), appended most significant byte first.  It only needs to
 *   be consistent between simulated nodes; it lets the hub inject corrupted
 *   frames that the receiving node detects and drops, like a real LON NI.
 */
static inline uint16_t LonSimCrc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return (uint16_t)~crc;
}

/*
 * Checks the CRC at the end of an LPDU.
 * Parameters:
 *   lpdu: LPDU bytes including the trailing 2-byte CRC
 *   len: LPDU length including the CRC (at least 3)
 * Returns:
 *   Non-zero if the CRC is valid
 */
static inline int LonSimCrcValid(const uint8_t *lpdu, size_t len)
{
    uint16_t crc = LonSimCrc16(lpdu, len - 2);
    return lpdu[len - 2] == (uint8_t)(crc >> 8) && lpdu[len - 1] == (uint8_t)crc;
}

#endif  // !defined(_LON_SIM_PROTO_H)
