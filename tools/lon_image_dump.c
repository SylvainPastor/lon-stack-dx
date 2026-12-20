/*
 * lon_image_dump.c
 *
 * Copyright (c) 2026 Sylvain Pastor
 * SPDX-License-Identifier: MIT
 * See LICENSE file for details.
 *
 * Title:   LON network image dump tool
 * Purpose: Decodes the LonNetworkImage persistent segment written by the LON
 *          Stack (Linux) and prints the network configuration of the device:
 *          domains, address table, NV configuration table and alias table.
 * Notes:   The image is a raw copy of the EEPROM structure of lcs/lcs_node.h,
 *          from configData to its end.  Its layout depends on the build
 *          configuration (table sizes, platform, packing): this tool is built
 *          by the stack CMakeLists.txt with the same compile definitions as the
 *          stack, and refuses an image whose length or table dimensions do not
 *          match.
 *
 *          Segment file layout (persistence/storage_persistence.c and
 *          persistence/lon_persistence.c):
 *            PersistentTransactionRecord  transaction signature and state
 *            IzotPersistenceHeader        length, signatures, version, checksum
 *            image                        EEPROM, from configData to the end
 *
 *          The checks follow IzotPersistentSegRestore() (lon_persistence.c)
 *          and InitEEPROM() (lcs_node.c); the checksum is verified with
 *          ValidatePersistenceChecksum(), which handles both segment format
 *          versions.
 *
 *          Exit status: 0 image valid; 1 error, or image rejected by the stack.
 */

#include <errno.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "lcs/lcs_node.h"
#include "persistence/lon_persistence.h"
#include "persistence/storage_persistence.h"

#define TOOL_NAME "lon_image_dump"
#define IMAGE_FILE_NAME "LonNetworkImage"

// Same values as persistence/storage_persistence.c (not exported)
#define TX_SIGNATURE 0x89ABCDEF
#define TX_DATA_VALID 0xFFFFFFFF

// Same values as persistence/lon_persistence.c (not exported)
#define IMAGE_ISI_SIGNATURE 0xCF82  // ISI_IMAGE_SIGNATURE0
#define IMAGE_MAX_VERSION 2         // CURRENT_VERSION

// Same default as abstraction/IzotHal.c (configDirectoryDefault); the stack
// stores its files in the directory part of it
#define CONFIG_PATH_DEFAULT "/var/lib/lon-device-stack/config"
#define CONFIG_PATH_ENV "LON_STACK_DX_CONFIG_FILE"

// Offset of the image in the EEPROM structure, and image size
#define IMAGE_OFFSET offsetof(EEPROM, configData)
#define IMAGE_SIZE (sizeof(EEPROM) - IMAGE_OFFSET)

// Highest selector of a bound NV; 0x3000 -- 0x3FFF mark an unbound NV
#define MAX_BOUND_SELECTOR 0x2FFF
// NV address table index meaning "no address table entry" (lcs/lcs_app.c)
#define NO_ADDRESS_INDEX 0xFF

static bool showAll = false;
static int nvCount = -1;  // -n COUNT; -1: not given

/*****************************************************************
 * Section: Helpers
 *****************************************************************/

static void PrintUsage(FILE *out)
{
    fprintf(out,
            "Usage: " TOOL_NAME " [-a] [-n COUNT] [-h] [PATH]\n"
            "\n"
            "Prints the network configuration stored in a LON Stack " IMAGE_FILE_NAME
            " file.\n"
            "\n"
            "PATH: the " IMAGE_FILE_NAME " file or the directory that contains it.\n"
            "  Without PATH, the file is looked up like the stack does: in the directory\n"
            "  part of $" CONFIG_PATH_ENV ", else of the stack default\n"
            "  " CONFIG_PATH_DEFAULT ".\n"
            "\n"
            "Options:\n"
            "  -a, --all        print every table entry, including unused ones\n"
            "  -n, --nv COUNT   print the first COUNT NV configuration entries (the NV\n"
            "                   count is not stored in the image)\n"
            "  -h, --help       show this help\n"
            "\n"
            "Exit status: 0 valid; 1 error or image rejected by the stack.\n");
}

static bool AllBytesAre(const void *data, size_t size, unsigned char value)
{
    const unsigned char *p = data;

    for (size_t i = 0; i < size; i++) {
        if (p[i] != value) {
            return false;
        }
    }
    return true;
}

static bool IsUnused(const void *data, size_t size)
{
    return AllBytesAre(data, size, 0x00) || AllBytesAre(data, size, 0xFF);
}

static void PrintHex(const void *data, size_t size)
{
    const unsigned char *p = data;

    for (size_t i = 0; i < size; i++) {
        printf("%s%02X", i ? " " : "", p[i]);
    }
}

static const char *NodeStateText(unsigned state)
{
    switch (state) {
    case IzotApplicationUnconfig:
        return "unconfigured";
    case IzotNoApplicationUnconfig:
        return "applicationless, unconfigured";
    case IzotConfigOnLine:
        return "configured, online";
    case IzotConfigOffLine:
        return "configured, hard offline";
    case IzotSoftOffLine:
        return "configured, soft offline";
    case IzotConfigByPass:
        return "configured, bypass";
    default:
        return "invalid";
    }
}

static const char *ServiceText(unsigned service)
{
    switch (service) {
    case IzotServiceAcknowledged:
        return "ackd";
    case IzotServiceRepeated:
        return "repeat";
    case IzotServiceUnacknowledged:
        return "unackd";
    default:
        return "?";
    }
}

/*
 * Resolves the image file path.
 * Parameters:
 *   path: PATH argument, or NULL
 *   file: receives the image file path
 * Returns:
 *   false if the path is too long.
 * Notes:
 *   An explicit PATH may be the file or its directory.  Without PATH, the
 *   stack rule is applied: directory part of $LON_STACK_DX_CONFIG_FILE, else
 *   of the stack default path (abstraction/IzotHal.c, HalInitStorage()).
 */
static bool ResolveImagePath(const char *path, char *file, size_t size)
{
    char dir[PATH_MAX];
    struct stat st;
    int len;

    if (path != NULL) {
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            len = snprintf(file, size, "%s/" IMAGE_FILE_NAME, path);
        } else {
            len = snprintf(file, size, "%s", path);
        }
    } else {
        path = getenv(CONFIG_PATH_ENV);
        if (path == NULL || *path == '\0') {
            path = CONFIG_PATH_DEFAULT;
        }
        if (strlen(path) >= sizeof(dir)) {
            return false;
        }
        strcpy(dir, path);
        len = snprintf(file, size, "%s/" IMAGE_FILE_NAME, dirname(dir));
    }
    return len >= 0 && (size_t)len < size;
}

/*****************************************************************
 * Section: Validation
 *****************************************************************/

/*
 * Checks the segment header like IzotPersistentSegRestore().
 * Returns:
 *   false if the stack would reject the segment.
 */
static bool CheckHeader(const PersistentTransactionRecord *tx,
        const IzotPersistenceHeader *header)
{
    bool ok = true;

    printf("  transaction: signature 0x%08X, state 0x%08X\n", tx->tx_signature,
            tx->tx_state);
    printf("  header: version %u, length %u, ISI signature 0x%04X, app signature 0x%08X,"
           " checksum 0x%04X\n",
            header->version, header->length, header->isiSignature, header->appSignature,
            header->checksum);
    if (tx->tx_signature != TX_SIGNATURE) {
        printf("  REJECTED by the stack: transaction signature, expected 0x%08X\n",
                TX_SIGNATURE);
        ok = false;
    }
    if (tx->tx_state != TX_DATA_VALID) {
        printf("  REJECTED by the stack: transaction state (write not completed)\n");
        ok = false;
    }
    if (header->isiSignature != IMAGE_ISI_SIGNATURE) {
        printf("  REJECTED by the stack: ISI signature, expected 0x%04X\n",
                IMAGE_ISI_SIGNATURE);
        ok = false;
    }
    if (header->version > IMAGE_MAX_VERSION) {
        printf("  REJECTED by the stack: version above %u\n", IMAGE_MAX_VERSION);
        ok = false;
    }
    printf("  note: the stack also rejects the image if the app signature is not the one"
           " of its application (not checked here)\n");
    return ok;
}

/*
 * Checks the table dimensions stored in the image like InitEEPROM().
 * Returns:
 *   false if the image was written with other table sizes.
 */
static bool CheckDimensions(const EEPROM *e)
{
    const Dimensions expected = {MAX_DOMAINS, NUM_ADDR_TBL_ENTRIES, NV_TABLE_SIZE,
            NV_ALIAS_TABLE_SIZE};

    if (memcmp(&e->dimensions, &expected, sizeof(expected)) != 0) {
        fprintf(stderr,
                TOOL_NAME ": table sizes domain %u, address %u, NV %u, alias %u, expected "
                          "%u, %u, %u, %u: image written by a different stack configuration\n",
                e->dimensions.domain, e->dimensions.address, e->dimensions.nv,
                e->dimensions.alias, expected.domain, expected.address, expected.nv,
                expected.alias);
        return false;
    }
    return true;
}

/*****************************************************************
 * Section: Table printing
 *****************************************************************/

static void PrintDomains(const EEPROM *e)
{
    printf("\nDomain table (%d entries)\n", MAX_DOMAINS);
    for (int i = 0; i < MAX_DOMAINS; i++) {
        const IzotDomain *d = &e->domainTable[i];
        unsigned length = IZOT_GET_ATTRIBUTE(*d, IZOT_DOMAIN_ID_LENGTH);
        bool invalid = IZOT_GET_ATTRIBUTE(*d, IZOT_DOMAIN_INVALID);

        printf("  [%d] %s id ", i, invalid ? "invalid" : "valid  ");
        if (length == 0) {
            printf("(zero length)");
        } else {
            PrintHex(d->Id, length <= IZOT_DOMAIN_ID_MAX_LENGTH ? length : 0);
        }
        printf(" (length %u), subnet/node %u/%u%s%s\n", length, d->Subnet,
                IZOT_GET_ATTRIBUTE(*d, IZOT_DOMAIN_NODE),
                IZOT_GET_ATTRIBUTE(*d, IZOT_DOMAIN_NONCLONE) ? ", non-clone" : "",
                !invalid && d->Subnet == 0 ? " (subnet 0: no address in this domain)" : "");
    }
}

static void PrintAddressEntry(int index, const IzotAddress *a)
{
    const unsigned char *raw = (const unsigned char *)a;

    printf("  [%3d] ", index);
    if (IZOT_GET_ATTRIBUTE(a->Group, IZOT_ADDRESS_GROUP_TYPE)) {
        printf("group %u, size %u, member %u, domain %u, retry %u", a->Group.Group,
                IZOT_GET_ATTRIBUTE(a->Group, IZOT_ADDRESS_GROUP_SIZE),
                IZOT_GET_ATTRIBUTE(a->Group, IZOT_ADDRESS_GROUP_MEMBER),
                IZOT_GET_ATTRIBUTE(a->Group, IZOT_ADDRESS_GROUP_DOMAIN),
                IZOT_GET_ATTRIBUTE(a->Group, IZOT_ADDRESS_GROUP_RETRY));
    } else if (raw[0] == IzotAddressSubnetNode) {
        printf("subnet/node %u/%u, domain %u, retry %u", a->SubnetNode.Subnet,
                IZOT_GET_ATTRIBUTE(a->SubnetNode, IZOT_ADDRESS_SN_NODE),
                IZOT_GET_ATTRIBUTE(a->SubnetNode, IZOT_ADDRESS_SN_DOMAIN),
                IZOT_GET_ATTRIBUTE(a->SubnetNode, IZOT_ADDRESS_SN_RETRY));
    } else if (raw[0] == IzotAddressBroadcast) {
        printf("broadcast, subnet %u (0 = domain), domain %u, retry %u", a->Broadcast.Subnet,
                IZOT_GET_ATTRIBUTE(a->Broadcast, IZOT_ADDRESS_BROADCAST_DOMAIN),
                IZOT_GET_ATTRIBUTE(a->Broadcast, IZOT_ADDRESS_BROADCAST_RETRY));
    } else if (raw[0] == IzotAddressUnassigned && a->Turnaround.Turnaround == 1) {
        printf("turnaround, retry %u",
                IZOT_GET_ATTRIBUTE(a->Turnaround, IZOT_ADDRESS_TURNAROUND_RETRY));
    } else if (raw[0] == IzotAddressUnassigned) {
        printf("unused");
    } else {
        printf("unknown type 0x%02X", raw[0]);
    }
    printf("  [");
    PrintHex(raw, sizeof(*a));
    printf("]\n");
}

static void PrintAddresses(const EEPROM *e)
{
    int used = 0;

    printf("\nAddress table (%d entries)\n", NUM_ADDR_TBL_ENTRIES);
    for (int i = 0; i < NUM_ADDR_TBL_ENTRIES; i++) {
        if (showAll || !IsUnused(&e->addrTable[i], sizeof(e->addrTable[i]))) {
            PrintAddressEntry(i, &e->addrTable[i]);
            used++;
        }
    }
    if (used == 0) {
        printf("  (all unused)\n");
    }
}

static void PrintNvConfig(int index, const IzotDatapointConfig *c)
{
    unsigned selector = (IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_SELHIGH) << 8) | c->SelectorLow;
    unsigned address = ADDR_INDEX(IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_ADDRESS_HIGH),
            IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_ADDRESS_LOW));
    char addressText[24];

    if (address == NO_ADDRESS_INDEX) {
        snprintf(addressText, sizeof(addressText), "no address entry");
    } else {
        snprintf(addressText, sizeof(addressText), "address entry %3u", address);
    }
    printf("  [%3d] %-6s selector 0x%04X %-7s %s, %s%s%s%s  [", index,
            IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_DIRECTION) ? "output" : "input", selector,
            selector <= MAX_BOUND_SELECTOR ? "bound" : "unbound", addressText,
            ServiceText(IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_SERVICE)),
            IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_PRIORITY) ? ", priority" : "",
            IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_AUTHENTICATION) ? ", authenticated" : "",
            IZOT_GET_ATTRIBUTE(*c, IZOT_DATAPOINT_TURNAROUND) ? ", turnaround" : "");
    PrintHex(c, sizeof(*c));
    printf("]\n");
}

/*
 * Prints the NV configuration table.
 * Notes:  The image does not store the NV count.  By default, the entries
 *         whose bytes are all zero are hidden: they are either not used, or
 *         input NVs bound to selector 0x0000 with address entry 0 (ackd),
 *         which cannot be told apart.  -n COUNT prints the first COUNT
 *         entries, -a all of them.
 */
static void PrintNvConfigs(const EEPROM *e)
{
    int hidden = 0;
    int count = showAll ? NV_TABLE_SIZE : nvCount;

    printf("\nNV configuration table (%d entries)\n", NV_TABLE_SIZE);
    for (int i = 0; i < NV_TABLE_SIZE; i++) {
        bool empty = IsUnused(&e->nvConfigTable[i], sizeof(e->nvConfigTable[i]));

        if (i < count || (count < 0 && !empty)) {
            PrintNvConfig(i, &e->nvConfigTable[i]);
        } else if (count < 0) {
            hidden++;
        }
    }
    if (hidden > 0) {
        printf("  (%d entries with all bytes 0x00 or 0xFF hidden: unused NVs, or input NVs"
               " bound to\n   selector 0x0000 with address entry 0; use -n COUNT to print"
               " the first COUNT NVs)\n",
                hidden);
    }
}

static void PrintAliases(const EEPROM *e)
{
    int used = 0;

    printf("\nAlias table (%d entries)\n", NV_ALIAS_TABLE_SIZE);
    for (int i = 0; i < NV_ALIAS_TABLE_SIZE; i++) {
        const IzotAliasConfig *a = &e->nvAliasTable[i];

        // An unused alias has no primary NV (0xFF)
        if (showAll || a->Primary != 0xFF) {
            PrintNvConfig(i, &a->Alias);
            printf("        primary NV %u%s\n", a->Primary,
                    a->Primary == 0xFF ? " (unused)" : "");
            used++;
        }
    }
    if (used == 0) {
        printf("  (all unused)\n");
    }
}

/*****************************************************************
 * Section: Main
 *****************************************************************/

int main(int argc, char *argv[])
{
    static const struct option longOptions[] = {
            {"all", no_argument, NULL, 'a'},
            {"nv", required_argument, NULL, 'n'},
            {"help", no_argument, NULL, 'h'},
            {NULL, 0, NULL, 0}};
    PersistentTransactionRecord tx;
    IzotPersistenceHeader header;
    static EEPROM eeprom;
    unsigned char *image = (unsigned char *)&eeprom + IMAGE_OFFSET;
    char path[PATH_MAX];
    unsigned long value;
    FILE *file;
    char *end;
    int opt;

    while ((opt = getopt_long(argc, argv, "an:h", longOptions, NULL)) != -1) {
        switch (opt) {
        case 'a':
            showAll = true;
            break;
        case 'n':
            value = strtoul(optarg, &end, 0);
            if (*optarg == '\0' || *optarg == '-' || *end != '\0' || value < 1 ||
                    value > NV_TABLE_SIZE) {
                fprintf(stderr, TOOL_NAME ": invalid NV count '%s' (1 -- %d)\n", optarg,
                        NV_TABLE_SIZE);
                return EXIT_FAILURE;
            }
            nvCount = (int)value;
            break;
        case 'h':
            PrintUsage(stdout);
            return EXIT_SUCCESS;
        default:
            PrintUsage(stderr);
            return EXIT_FAILURE;
        }
    }
    if (argc - optind > 1) {
        PrintUsage(stderr);
        return EXIT_FAILURE;
    }
    if (!ResolveImagePath(optind < argc ? argv[optind] : NULL, path, sizeof(path))) {
        fprintf(stderr, TOOL_NAME ": path too long\n");
        return EXIT_FAILURE;
    }

    file = fopen(path, "rb");
    if (file == NULL) {
        fprintf(stderr, TOOL_NAME ": cannot open %s: %s\n", path, strerror(errno));
        return EXIT_FAILURE;
    }
    if (fread(&tx, sizeof(tx), 1, file) != 1 || fread(&header, sizeof(header), 1, file) != 1) {
        fprintf(stderr, TOOL_NAME ": %s: file too short for a segment header\n", path);
        fclose(file);
        return EXIT_FAILURE;
    }

    printf("File %s\n", path);
    if (!CheckHeader(&tx, &header)) {
        // Not decoded: the stack would not load this segment
        fprintf(stderr, TOOL_NAME ": %s: segment rejected by the stack\n", path);
        fclose(file);
        return EXIT_FAILURE;
    }
    if (header.length != IMAGE_SIZE) {
        fprintf(stderr,
                TOOL_NAME ": %s: image length %u, expected %zu: image written by a "
                          "different stack configuration\n",
                path, header.length, (size_t)IMAGE_SIZE);
        fclose(file);
        return EXIT_FAILURE;
    }
    if (fread(image, IMAGE_SIZE, 1, file) != 1) {
        fprintf(stderr, TOOL_NAME ": %s: image truncated (expected %zu bytes)\n", path,
                (size_t)IMAGE_SIZE);
        fclose(file);
        return EXIT_FAILURE;
    }
    fclose(file);
    if (!CheckDimensions(&eeprom)) {
        return EXIT_FAILURE;
    }

    // Same check as the stack (format version 1 or 2)
    if (!ValidatePersistenceChecksum(&header, image)) {
        printf("  REJECTED by the stack: checksum\n");
        fprintf(stderr, TOOL_NAME ": %s: segment rejected by the stack\n", path);
        return EXIT_FAILURE;
    }
    printf("  checksum: ok (format version %u)\n", header.version);

    printf("\nNode\n");
    printf("  state %u (%s), app signature 0x%08X, error log %d\n", eeprom.nodeState,
            NodeStateText(eeprom.nodeState), eeprom.appSignature, (int)eeprom.errorLog);
    printf("  table sizes: domain %u, address %u, NV %u, alias %u\n",
            eeprom.dimensions.domain, eeprom.dimensions.address, eeprom.dimensions.nv,
            eeprom.dimensions.alias);
    printf("  location ");
    PrintHex(eeprom.configData.Location, sizeof(eeprom.configData.Location));
    printf(", channel ID %u\n", IZOT_GET_UNSIGNED_WORD(eeprom.configData.ChannelId));

    PrintDomains(&eeprom);
    PrintAddresses(&eeprom);
    PrintNvConfigs(&eeprom);
    PrintAliases(&eeprom);

    return EXIT_SUCCESS;
}
