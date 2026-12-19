/*
 * LonStackExample1.h
 *
 * Copyright (c) 2023-2026 EnOcean
 * SPDX-License-Identifier: MIT
 * See LICENSE file for details.
 * 
 * Title:   LON Stack Example 1
 * Purpose: Provides a simple example application for the LON Stack.
 */

#include "izot/IzotApi.h"  // IWYU pragma: keep
#ifdef __cplusplus
extern "C" {
#endif

// Domain definition.
#define EXAMPLE_DOMAIN_LENGTH 1
#define EXAMPLE_DOMAIN_ID 0x51
#define EXAMPLE_SUBNET 0x23
#define EXAMPLE_NODE 12

// Example target device definition.  The target device is for a self-installed
// connection to a second device running the same application.  The target device
// must be in the same domain, and must have a different subnet and/or node ID.
// When building the application image for the second device, assign the
// EXAMPLE_TARGET_SUBNET and EXAMPLE_TARGET_NODE values for the first device
// to the EXAMPLE_SUBNET and EXAMPLE_NODE values of the second device, and
// change the EXAMPLE_TARGET_SUBNET and EXAMPLE_TARGET_NODE values for the
// second device.
#define EXAMPLE_TARGET_SUBNET 0x23
#define EXAMPLE_TARGET_NODE 15

// On Linux, the values above are defaults that can be overridden at run time
// with the following environment variables, so that two instances of the same
// executable can be connected to each other (for example on the virtual LON
// channel): swap the node and target values between the two instances.
// Values are decimal or hexadecimal with a 0x prefix.
#define EXAMPLE_SUBNET_ENV "LON_EXAMPLE_SUBNET"                // 1 -- 255
#define EXAMPLE_NODE_ENV "LON_EXAMPLE_NODE"                    // 1 -- 127
#define EXAMPLE_TARGET_SUBNET_ENV "LON_EXAMPLE_TARGET_SUBNET"  // 1 -- 255
#define EXAMPLE_TARGET_NODE_ENV "LON_EXAMPLE_TARGET_NODE"      // 1 -- 127

/*****************************************************************
 * Section: Function Declarations
 *****************************************************************/

extern LonStatusCode SetUpExample1(void);
extern LonStatusCode LoopExample1(void);

#ifdef __cplusplus
}
#endif
