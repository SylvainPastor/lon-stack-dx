/*
 * lon_sim_link.c
 *
 * Copyright (c) 2026 Sylvain Pastor
 * SPDX-License-Identifier: MIT
 * See LICENSE file for details.
 *
 * Title:   LON Virtual Channel Network Interface
 * Purpose: Emulates a LON USB network interface in layer 2 mode on top of
 *          the virtual channel hub (lon_sim_hub), so that several LON Stack
 *          DX processes can communicate on the same machine without any
 *          LON hardware.
 * Notes:   This file replaces lon_usb/lon_usb_link.c when the stack is built
 *          with LON_SIM=ON.  It implements the lon_usb_link.h API used by
 *          lcs/lcs_link.c, so the rest of the stack is unchanged:
 *            - WriteLonUsbMsg() turns the downlink L2 frame into an LPDU,
 *              appends a CRC, and sends it to the hub;
 *            - ReadLonUsbMsg() returns LPDUs received from the hub as
 *              incoming L2 frames, after a CRC check;
 *            - ReadUsbNiUid() returns the unique ID taken from the
 *              LON_SIM_NEURON_ID environment variable.
 *          The hub socket path is taken from LON_SIM_SOCKET, or defaults to
 *          LON_SIM_DEFAULT_SOCKET.  When the hub is not reachable the node
 *          keeps running and retries periodically; frames sent meanwhile are
 *          lost, like on a disconnected channel.
 *
 *          Socket I/O is done here rather than in the HAL (IzotHal.c): the
 *          virtual channel is a Linux-only test facility that replaces the
 *          whole LON USB driver, and keeping it in lon_sim/ leaves the HAL
 *          and the production drivers untouched.  Timing and logging use the
 *          OSAL like the rest of the stack.
 *
 *          Hub disconnections are logged without a LonStatusCode error code:
 *          OsalPrintLog() saves error codes in the persistent error log, and
 *          a missing hub is a normal situation in simulation.
 */

#include "izot/IzotPlatform.h"  // IWYU pragma: keep

#if LINK_IS(USB_MIP)

#if !OS_IS(LINUX)
#error "The LON virtual channel (LON_SIM) is only supported on Linux"
#endif

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "abstraction/IzotOsal.h"
#include "lon_sim/lon_sim_proto.h"
#include "lon_usb/lon_usb_link.h"

// Interval between two attempts to connect to the hub (milliseconds)
#define HUB_RECONNECT_INTERVAL_MS 1000

/*****************************************************************
 * Section: Globals
 *****************************************************************/

static bool simLinkOpened = false;  // OpenLonUsbLink() succeeded
static int hubFd = -1;              // Hub socket, -1 if disconnected
static IzotUniqueId simUid;         // Unique ID of this node
static char hubSocketPath[sizeof(((struct sockaddr_un *)0)->sun_path)];
static OsalTickCount lastConnectAttemptTicks = 0;  // Last connect attempt
static bool hubUnreachableLogged = false;          // Avoid repeating the same log

// Virtual NI statistics, logged on each hub disconnection
static struct {
    unsigned long txFrames;
    unsigned long txFailed;
    unsigned long rxFrames;
    unsigned long rxCrcErrors;
    unsigned long rxInvalid;
} simStats;

/*****************************************************************
 * Section: Local Functions
 *****************************************************************/

/*
 * Parses a unique ID such as "01:02:03:04:05:06", "01-02-03-04-05-06" or
 * "010203040506".
 * Parameters:
 *   text: string to parse
 *   uid: receives the unique ID
 * Returns:
 *   true if the string is a valid unique ID
 */
static bool ParseUniqueId(const char *text, IzotUniqueId uid)
{
    int count = 0;
    const char *p = text;

    while (*p && count < IZOT_UNIQUE_ID_LENGTH) {
        if (*p == ':' || *p == '-' || *p == ' ') {
            p++;
            continue;
        }
        if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1])) {
            return false;
        }
        char hex[3] = {p[0], p[1], '\0'};
        uid[count++] = (IzotByte)strtoul(hex, NULL, 16);
        p += 2;
    }
    while (*p == ':' || *p == '-' || *p == ' ') {
        p++;
    }
    return count == IZOT_UNIQUE_ID_LENGTH && *p == '\0';
}

/*
 * Closes the hub connection.
 * Parameters:
 *   reason: text logged with the disconnection
 */
static void HubDisconnect(const char *reason)
{
    if (hubFd >= 0) {
        close(hubFd);
        hubFd = -1;
        OsalPrintLog(ERROR_LOG, LonStatusNoError,
                "HubDisconnect: Disconnected from hub %s (%s); TX %lu frames (%lu "
                "failed), RX %lu frames (%lu CRC errors, %lu invalid)",
                hubSocketPath, reason, simStats.txFrames, simStats.txFailed,
                simStats.rxFrames, simStats.rxCrcErrors, simStats.rxInvalid);
    }
}

/*
 * Connects to the hub and announces this node.
 * Returns:
 *   true if connected
 */
static bool HubConnect(void)
{
    struct sockaddr_un addr;
    uint8_t hello[LON_SIM_HELLO_LEN];
    int fd;

    lastConnectAttemptTicks = OsalGetTickCount();
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        OsalPrintLog(ERROR_LOG, LonStatusOpenFailed, "HubConnect: socket() failed: %s",
                strerror(errno));
        return false;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, hubSocketPath, sizeof(addr.sun_path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (!hubUnreachableLogged) {
            OsalPrintLog(ERROR_LOG, LonStatusNoError,
                    "HubConnect: Hub %s not reachable (%s); retrying every %d ms",
                    hubSocketPath, strerror(errno), HUB_RECONNECT_INTERVAL_MS);
            hubUnreachableLogged = true;
        }
        close(fd);
        return false;
    }

    hello[0] = LON_SIM_MSG_HELLO;
    hello[1] = LON_SIM_PROTO_VERSION;
    memcpy(&hello[2], simUid, LON_SIM_UID_LEN);
    if (send(fd, hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t)sizeof(hello)) {
        OsalPrintLog(ERROR_LOG, LonStatusNoError, "HubConnect: HELLO to hub failed: %s",
                strerror(errno));
        close(fd);
        return false;
    }

    hubFd = fd;
    hubUnreachableLogged = false;
    OsalPrintLog(INFO_LOG, LonStatusNoError, "HubConnect: Connected to hub %s",
            hubSocketPath);
    return true;
}

/*
 * Connects to the hub if disconnected and the retry interval elapsed.
 * Returns:
 *   true if connected
 */
static bool HubEnsureConnected(void)
{
    if (hubFd >= 0) {
        return true;
    }
    if ((OsalTickCount)(OsalGetTickCount() - lastConnectAttemptTicks) <
            HUB_RECONNECT_INTERVAL_MS) {
        return false;
    }
    return HubConnect();
}

/*****************************************************************
 * Section: lon_usb_link.h API
 *****************************************************************/

/*
 * Opens the virtual LON network interface.
 * Parameters:
 *   lon_dev_name, usb_dev_name, lon_usb_iface_type, usb_line_discipline:
 *     ignored; kept for compatibility with the LON USB link API
 * Returns:
 *   LonStatusNoError on success; LonStatusOpenFailed if LON_SIM_NEURON_ID
 *   is set but invalid
 * Notes:
 *   The hub does not need to be running: the connection is retried
 *   periodically.  If LON_SIM_NEURON_ID is not set, a unique ID is derived
 *   from the process ID; set it explicitly to keep a stable identity
 *   across runs.
 */
LonStatusCode OpenLonUsbLink(char *lon_dev_name, char *usb_dev_name,
        LonUsbIfaceType lon_usb_iface_type, int usb_line_discipline)
{
    const char *socketEnv = getenv(LON_SIM_SOCKET_ENV);
    const char *uidEnv = getenv(LON_SIM_NEURON_ID_ENV);
    const char *socketPath =
            (socketEnv && *socketEnv) ? socketEnv : LON_SIM_DEFAULT_SOCKET;

    (void)lon_dev_name;
    (void)usb_dev_name;
    (void)lon_usb_iface_type;
    (void)usb_line_discipline;

    if (simLinkOpened) {
        return LonStatusNoError;
    }

    if (strlen(socketPath) >= sizeof(hubSocketPath)) {
        OsalPrintLog(ERROR_LOG, LonStatusOpenFailed,
                "OpenLonUsbLink: Hub socket path too long: %s", socketPath);
        return LonStatusOpenFailed;
    }
    snprintf(hubSocketPath, sizeof(hubSocketPath), "%s", socketPath);

    if (uidEnv && *uidEnv) {
        if (!ParseUniqueId(uidEnv, simUid)) {
            OsalPrintLog(ERROR_LOG, LonStatusOpenFailed,
                    "OpenLonUsbLink: Invalid %s value '%s' (expected 6 hex bytes, "
                    "e.g. 01:02:03:04:05:06)",
                    LON_SIM_NEURON_ID_ENV, uidEnv);
            return LonStatusOpenFailed;
        }
    } else {
        unsigned int pid = (unsigned int)getpid();
        simUid[0] = 0xFE;
        simUid[1] = 0x51;
        simUid[2] = 0x4D;
        simUid[3] = (IzotByte)(pid >> 16);
        simUid[4] = (IzotByte)(pid >> 8);
        simUid[5] = (IzotByte)pid;
        OsalPrintLog(ERROR_LOG, LonStatusNoError,
                "OpenLonUsbLink: %s not set; using a PID-based unique ID",
                LON_SIM_NEURON_ID_ENV);
    }

    memset(&simStats, 0, sizeof(simStats));
    simLinkOpened = true;
    OsalPrintLog(INFO_LOG, LonStatusNoError,
            "OpenLonUsbLink: Virtual NI opened, unique ID %02X:%02X:%02X:%02X:%02X:%02X, "
            "hub %s",
            simUid[0], simUid[1], simUid[2], simUid[3], simUid[4], simUid[5],
            hubSocketPath);
    HubConnect();
    return LonStatusNoError;
}

/*
 * Reads the unique ID of the virtual LON network interface.
 * Parameters:
 *   uid_buffer: Buffer to receive the unique ID
 * Returns:
 *   LonStatusNoError on success; LonStatusInvalidInterfaceId if the link
 *   is not open, like the LON USB driver
 */
LonStatusCode ReadUsbNiUid(IzotUniqueId *uid_buffer)
{
    if (!simLinkOpened) {
        return LonStatusInvalidInterfaceId;
    }
    if (uid_buffer == NULL) {
        return LonStatusInvalidParameter;
    }
    memcpy(uid_buffer, simUid, IZOT_UNIQUE_ID_LENGTH);
    return LonStatusNoError;
}

/*
 * Checks if the virtual LON link is ready, i.e. connected to the hub.
 * Returns:
 *   true if frames can be sent; false otherwise
 */
bool LonUsbLinkReady(void) { return simLinkOpened && HubEnsureConnected(); }

/*
 * Sends a downlink frame on the virtual channel.
 * Parameters:
 *   input_frame: L2 frame built by the link layer; pdu[0] is the LPDU
 *                header and pdu[1..] the NPDU
 * Returns:
 *   LonStatusNoError on success; LonStatusCode error code otherwise
 * Notes:
 *   Only layer 2 packets (LonNiNetworkMgmtCmd) are sent; other local NI
 *   commands are accepted and ignored.  The CRC is appended here, as a
 *   real LON NI would do on the wire.
 */
LonStatusCode WriteLonUsbMsg(const LonDataFrame *input_frame)
{
    uint8_t msg[LON_SIM_MAX_MSG_LEN];
    size_t lpduLen;
    uint16_t crc;
    ssize_t sent;

    if (!simLinkOpened) {
        return LonStatusNotOpen;
    }
    if (input_frame == NULL) {
        return LonStatusInvalidParameter;
    }
    if (input_frame->ni_command != LonNiNetworkMgmtCmd) {
        OsalPrintLog(DETAIL_TRACE_LOG, LonStatusNoError,
                "WriteLonUsbMsg: Ignoring local NI command 0x%02X",
                input_frame->ni_command);
        return LonStatusNoError;
    }
    // short_pdu_length = LPDU header + NPDU, CRC not included
    lpduLen = (size_t)input_frame->short_pdu_length + 2;
    if (input_frame->short_pdu_length < 2 || lpduLen > LON_SIM_MAX_LPDU_LEN) {
        simStats.txFailed++;
        OsalPrintLog(ERROR_LOG, LonStatusInvalidMessageLength,
                "WriteLonUsbMsg: Invalid downlink frame length %u",
                input_frame->short_pdu_length);
        return LonStatusInvalidMessageLength;
    }
    if (!HubEnsureConnected()) {
        simStats.txFailed++;
        return LonStatusLniWriteFailure;
    }

    msg[0] = LON_SIM_MSG_FRAME;
    memcpy(&msg[1], input_frame->pdu, input_frame->short_pdu_length);
    crc = LonSimCrc16(&msg[1], input_frame->short_pdu_length);
    msg[1 + input_frame->short_pdu_length] = (uint8_t)(crc >> 8);
    msg[2 + input_frame->short_pdu_length] = (uint8_t)crc;

    sent = send(hubFd, msg, 1 + lpduLen, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent != (ssize_t)(1 + lpduLen)) {
        simStats.txFailed++;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            OsalPrintLog(ERROR_LOG, LonStatusLniWriteFailure,
                    "WriteLonUsbMsg: Hub socket full, frame lost");
        } else {
            HubDisconnect(sent < 0 ? strerror(errno) : "short write");
        }
        return LonStatusLniWriteFailure;
    }
    simStats.txFrames++;

    OsalPrintMessage(PACKET_TRACE_LOG, "WriteLonUsbMsg: TX LPDU ", &msg[1], lpduLen);
    return LonStatusNoError;
}

/*
 * Reads an uplink frame from the virtual channel, if available.
 * Parameters:
 *   out_msg: receives the frame as an incoming L2 frame
 *            (LonNiIncomingL2Cmd, pdu = LPDU header + NPDU + CRC)
 * Returns:
 *   LonStatusNoError if a frame was read; LonStatusNoMessageAvailable if
 *   none is available; LonStatusCode error code otherwise
 * Notes:
 *   Non-blocking.  Frames with an invalid CRC are dropped, as a real LON NI
 *   would do.
 */
LonStatusCode ReadLonUsbMsg(LonDataFrame *out_msg)
{
    uint8_t msg[LON_SIM_MAX_MSG_LEN + 1];
    size_t lpduLen;
    ssize_t len;

    if (!simLinkOpened) {
        return LonStatusNotOpen;
    }
    if (out_msg == NULL) {
        return LonStatusInvalidParameter;
    }
    if (!HubEnsureConnected()) {
        return LonStatusNoMessageAvailable;
    }

    len = recv(hubFd, msg, sizeof(msg), MSG_DONTWAIT);
    if (len < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            HubDisconnect(strerror(errno));
        }
        return LonStatusNoMessageAvailable;
    }
    if (len == 0) {
        HubDisconnect("hub closed the connection");
        return LonStatusNoMessageAvailable;
    }
    if (msg[0] != LON_SIM_MSG_FRAME) {
        simStats.rxInvalid++;
        return LonStatusNoMessageAvailable;
    }
    lpduLen = (size_t)len - 1;
    if (lpduLen < LON_SIM_MIN_LPDU_LEN || lpduLen > LON_SIM_MAX_LPDU_LEN ||
            lpduLen > sizeof(out_msg->pdu)) {
        simStats.rxInvalid++;
        OsalPrintLog(ERROR_LOG, LonStatusInvalidMessageLength,
                "ReadLonUsbMsg: Invalid uplink LPDU length %zu", lpduLen);
        return LonStatusNoMessageAvailable;
    }
    if (!LonSimCrcValid(&msg[1], lpduLen)) {
        simStats.rxCrcErrors++;
        OsalPrintLog(PACKET_TRACE_LOG, LonStatusNoError,
                "ReadLonUsbMsg: RX LPDU dropped, CRC error (%lu so far)",
                simStats.rxCrcErrors);
        return LonStatusNoMessageAvailable;
    }

    out_msg->ni_command = LonNiIncomingL2Cmd;
    out_msg->short_pdu_length = (uint8_t)lpduLen;
    memcpy(out_msg->pdu, &msg[1], lpduLen);
    simStats.rxFrames++;

    OsalPrintMessage(PACKET_TRACE_LOG, "ReadLonUsbMsg: RX LPDU ", &msg[1], lpduLen);
    return LonStatusNoError;
}

/*
 * Sends pending downlink messages to the network interface.
 * Notes:
 *   Nothing to do: WriteLonUsbMsg() sends frames to the hub immediately.
 */
void LonUsbDownlinkSend(void) {}

#if USB_UPLINK_IS(INTERRUPT)
/*
 * Uplink interrupt handler of the LON USB link API.
 * Notes:
 *   Not used: the virtual NI is always polled.
 */
void LonUsbMsgIsr(uint8_t *usb_data, size_t usb_data_len)
{
    (void)usb_data;
    (void)usb_data_len;
}
#endif  // USB_UPLINK_IS(INTERRUPT)

#endif  // LINK_IS(USB_MIP)
