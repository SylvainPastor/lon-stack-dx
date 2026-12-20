# lon-stack-dx

The EnOcean LON Stack DX enables Industrial IoT developers to build networks of communicating devices using any processor supporting the C programming language. Devices with the LON Stack DX can exchange data with each other on an easy-to-use publish-subscribe data model over IP or native LON channels. LON devices can collect data from physical sensors built to monitor the built environment including temperature, humidity, light-level, power-consumption, or moisture, and make the data available to other LON devices in the same network. Using data received from other LON devices or local sensors, LON devices can also control physical actuators such as LED dimmers, motor controllers, damper controllers, and solenoids. The LON protocol is an open standard defined by the ISO/IEC 14908 series of standards.

A larger implementation of the LON stack is available in the LON Stack EX available at [Izot Lon Stack EX](https://github.com/izot/lon-stack-ex).  The LON Stack EX implements optional features of the LON protocol that are suitable for edge servers and workstations implementing the LON protocol.

## Key Architectural Components

- **Abstraction Layers**: `abstraction/IzotCal.c`, `abstraction/IzotHal.c`, `abstraction/IzotOsal.c` provide platform, hardware, and OS abstraction.
- **API Entry Points**: `IzotApi.c` and `include/izot/IzotApi.h` expose the main stack API. Key functions include `IzotCreateStack()`, `IzotRegisterStaticDatapoint()`, `IzotStartStack()`, and `IzotEventPump()` for the stack lifecycle.
- **Protocol Layers**: Located under `lcs/`. The layers handle Application/Presentation, Session/Transport, Network, and Data Link concerns.
- **LON/IP**: `lon_udp/ipv4_to_lon_udp.c` implements the LON/IP over Ethernet or Wi-Fi data link layer.
- **LON Native**: `lon_usb/lon_usb_link.c` implements the LON over USB data link layer using the U60 network interface with MIP/U50 or MIP/U61 firmware.
- **LON Virtual Channel**: `lon_sim/lon_sim_link.c` replaces the LON USB data link with a virtual network interface connected to the `lon_sim_hub` process, so that several LON Stack DX processes can communicate on one Linux machine without any LON hardware.  See [Virtual LON Channel](#virtual-lon-channel).
- **Persistence**: `persistence/lon_persistence.c` and `persistence/storage_persistence.c` handle flash and persistent storage.
- **Example**: `example/LonStackExample1.c` implements a simple example for the LON stack.
- **Test**: `test/LonStackTest.scr` implements a test script for NodeUtil.

## Developer Workflows

- **Build**: The project uses CMake (`CMakeLists.txt`, `CMakePresets.json`). Source and header files are explicitly listed.
- **Stack Initialization**: A typical application should first call `IzotCreateStack()`, then register datapoints, and finally call `IzotStartStack()`. The main loop must recurrently call `IzotEventPump()`.
- **Datapoint (Network Variable) Handling**:
  - Declare a C variable and an `IzotDatapointDefinition`.
  - Register it using `IzotRegisterStaticDatapoint()`.
  - To send an update, modify the C variable and call `IzotPropagate()` or `IzotPropagateByIndex()`.
  - To receive updates, register a handler using `IzotDatapointUpdateOccurredRegistrar()`.
- **Application Messaging**:
  - Send messages with `IzotSendMsg()`.
  - Receive messages by registering a handler with `IzotMsgArrivedRegistrar()`.

## Key Files & Directories

- `IzotApi.c`: Core LON stack API implementation.
- `lcs/`: Main LON protocol stack implementation files.
- `lon_udp/`: LON-over-UDP (LON/IP over Ethernet or Wi-Fi) implementation.
- `lon_usb/`: LON-over-USB (LON over U60 with MIP/U50 or MIP/U61) implementation.
- `lon_sim/`: Virtual LON channel (simulated network interface and hub) for offline development and testing.
- `abstraction/`: OS and hardware abstraction layers.
- `persistence/`: Data persistence logic.
- `include/`: Public header files for the stack.
- `example/`: Example applications.
- `tools/`: Linux development tools (`lon_image_dump`).
- `test/`: Test script.
- `CMakeLists.txt`: Main build configuration file.
- `README.md`: General project information.

## Virtual LON Channel

The virtual LON channel lets you run several purely software LON nodes on the same Linux machine, without any LON hardware.  Each node is a LON Stack DX process; all nodes connect to a hub process that emulates a shared LON channel such as a TP/FT-10 twisted pair: every frame sent by a node is received by all other nodes, and address filtering is done by the stack as on a native channel.

The virtual network interface (`lon_sim/lon_sim_link.c`) implements the same API as the LON USB driver (`lon_usb/lon_usb_link.c`) and replaces it at build time, so the protocol layers (`lcs/`) are unchanged.  Nodes and hub communicate through a Unix domain socket (`SOCK_SEQPACKET`); the protocol is defined in `include/lon_sim/lon_sim_proto.h`.

### Build

```sh
make sim
```

This configures CMake with `-DLON_SIM=ON` in `build/sim` (override with `SIM_BUILD_DIR`) and builds:

- `build/sim/lon_stack_example1` -- the example application using the virtual network interface.
- `build/sim/lon_sim_hub` -- the virtual channel hub.

`LON_SIM` requires `LINK_ID=LINK_ID_USB_MIP` (the default) and Linux.

### Node Configuration

Each node is configured with environment variables:

| Variable | Description |
|---|---|
| `LON_SIM_NEURON_ID` | Unique (Neuron) ID of the node, for example `01:02:03:04:05:06` or `010203040506`.  If not set, an ID is derived from the process ID; set it to keep a stable identity across runs. |
| `LON_SIM_SOCKET` | Hub socket path.  Default: `/tmp/lon-sim-hub.sock`. |
| `LON_STACK_DX_CONFIG_FILE` | Persistent configuration file path.  Must be different for each node, for example `/tmp/node1/config`, otherwise nodes overwrite each other's configuration. |

Each node also needs its own LON address (domain, subnet, node).  The example application reads it from the following environment variables (decimal, or hexadecimal with a `0x` prefix), with compile-time defaults from `example/LonStackExample1.h`:

| Variable | Default | Description |
|---|---|---|
| `LON_EXAMPLE_SUBNET` | `0x23` (35) | Subnet of this device (1 -- 255) |
| `LON_EXAMPLE_NODE` | `12` | Node ID of this device (1 -- 127) |
| `LON_EXAMPLE_TARGET_SUBNET` | `0x23` (35) | Subnet of the device its output NVs are bound to |
| `LON_EXAMPLE_TARGET_NODE` | `15` | Node ID of the device its output NVs are bound to |

A node does not require the hub to be running: it retries the connection every second, and frames sent while disconnected are lost, as on a disconnected channel.

### Hub

```sh
lon_sim_hub [-s PATH] [-l PCT] [-c PCT] [-d MS] [-S SEED] [-v|-vv]
```

| Option | Description |
|---|---|
| `-s PATH` | Socket path.  Default: `$LON_SIM_SOCKET` or `/tmp/lon-sim-hub.sock`. |
| `-l PCT` | Loss probability per delivery, in percent. |
| `-c PCT` | Corruption probability per delivery, in percent.  One bit is flipped; the receiving node detects the CRC error and drops the frame, as a real LON network interface does. |
| `-d MS` | Delay applied to every frame, in milliseconds. |
| `-S SEED` | Random seed, to reproduce a fault injection scenario. |
| `-v`, `-vv` | Log every frame; `-vv` also dumps frames in hexadecimal. |

Faults are drawn per delivery, so a frame can be lost or corrupted for some nodes only.  The hub prints statistics when stopped with Ctrl-C.

### Example

```sh
# Terminal 1: hub with 5% loss
build/sim/lon_sim_hub -v -l 5

# Terminal 2: node 12, bound to node 15
LON_SIM_NEURON_ID=01:00:00:00:00:01 LON_STACK_DX_CONFIG_FILE=/tmp/node1/config \
    LON_EXAMPLE_NODE=12 LON_EXAMPLE_TARGET_NODE=15 build/sim/lon_stack_example1

# Terminal 3: node 15, bound to node 12
LON_SIM_NEURON_ID=01:00:00:00:00:02 LON_STACK_DX_CONFIG_FILE=/tmp/node2/config \
    LON_EXAMPLE_NODE=15 LON_EXAMPLE_TARGET_NODE=12 build/sim/lon_stack_example1
```

### Limitations

- Linux only.
- The channel has no bit rate: frames are delivered immediately (use `-d` to add latency).

## Tools

Linux development tools in `tools/`, built with `make tools` (CMake option
`LON_STACK_BUILD_TOOLS=ON`, `OFF` by default) into `build/tools/`.

### lon_image_dump

Prints the network configuration that a device stores in its `LonNetworkImage`
persistent file: node state, domain table, address table, NV configuration
table (selector, direction, address table entry, service) and alias table.

```sh
lon_image_dump [-a] [-n COUNT] [PATH]
```

`PATH` is the `LonNetworkImage` file or its directory.  Without `PATH`, the
file is looked up like the stack does: in the directory part of
`$LON_STACK_DX_CONFIG_FILE`, else in `/var/lib/lon-device-stack` (directory
part of the stack default `/var/lib/lon-device-stack/config`).

Unused table entries are hidden; `-a` prints them all.  The image does not
store the NV count, and an input NV bound to selector `0x0000` with address
entry 0 cannot be told apart from an unused entry: `-n COUNT` prints the
first `COUNT` NV configuration entries.

The file is a raw copy of the stack's `EEPROM` structure (`lcs/lcs_node.h`),
whose layout depends on the build configuration (table sizes, platform).  The
tool is therefore built by this `CMakeLists.txt` with the same compile
definitions as the stack, and refuses an image whose length or table
dimensions do not match.  It applies the checks of the stack when it loads
the segment (transaction record, ISI signature, version, checksum), except
the application signature, which it only prints.

Exit status: 0 valid; 1 error or segment rejected by the stack.

## File Structure

Following is a high-level summary of the LON Stack DX file structure.

### Definitions

- IzotCal.c/h -- IP connectivity abstraction layer.
- IzotHal.c/h -- Hardware abstraction layer.
- IzotOsal.c/h -- Operating system abstraction layer.
- IzotPlatform.h -- Platform dependant flags and basic data types.
- lcs_node.c -- LON Stack data structure access functions.

### Implementation

- IzotAPI.c/h -- Top-level API; this is the primary application interface to LON Stack
- IzotCreateStack() -- LON Stack initialization
- IzotRegisterStaticDatapoint() -- Static datapoint registration
- IzotRegisterMemoryWindow() -- Virtual memory window registration
- IzotStartStack() -- Starts LON Stack
- IzotEventPump() -- LON Stack event pump API for the main event loop
  - Lcs.c -- LON Stack main entry points
    - LCS_Service() -- LON Stack event pump for the main event loop
      - lcs_app.c -- Layer 7 - 6 (application and presentation layers)
        - APPSend() -- Send application and presentation layer message
        - APPReceive() -- Receive application and presentation layer message
      - lcs_tsa.c -- Layers 5 - 4 (session and transport layers)
        - SNSend() -- Session layer send processing
        - SNReceive() -- Session layer receive processing
        - TPSend() -- Transport layer send processing
        - TPReceive() -- Transport layer receive processing
        - AuthSend() -- Authenticated message send processing
        - AuthReceive() -- Authenticated message receive processing
      - lcs_tcs.c -- Transaction control sublayer used by Layers 4 and 5
      - lcs_network.c -- Layer 3 (network layer)
        - NWSend() -- Network layer send processing
        - NWReceive() -- Network layer receive processing
      - lcs_link.c -- Layer 2 (data link layer) for a LON USB or MIP data link
        - LKSend() -- LON USB or MIP data link layer send processing
        - LKReceive() -- LON USB or MIP data link layer receive processing
      - ip_v4_to_lon_udp.c -- Layer 2 (data link layer) for a LON UDP/IP data link
        - LsUDPSend() -- LON UDP/IP data link layer send processing
        - LsUDPReceive() -- LON UDP/IP data link layer receive processing
      - lcs_physical.h -- Layer 1 (physical layer) data structures for a Neuron MIP data link

## LON Stack Lifetime

To manage LON stack lifetime use the following functions:

- IzotCreateStack() -- LON Stack initialization.  Call first.
- IzotRegisterStaticDatapoint() -- Static datapoint registration.  Call once per static datapoint after IzotCreateStack().
- IzotRegisterMemoryWindow() -- Virtual memory window registration.  Call once after IzotCreateStack() if using the optional LON virtual memory window (DMF).
- IzotStartStack() -- Starts LON Stack.  Call once after IzoTCreateStack() and any optional calls to IzotRegisterStaticDatapoint() and IzotRegisterMemoryWindow(),
- IzotRegisterStaticDatapoint(), and IzotRegisterMemoryWindows().
- IzotEventPump() -- LON Stack event pump API for the main event loop.  Call periodically as described in the IzotEventPump() comments.

To configure the domain, subnet, and node ID for self-installation use the following function:

- IzotUpdateDomain()

To configure an address table entry for self-installation use the following function:

- IzotUpdateAddressConfig()

To change the mode for a device to configured and online after setting the domain and address table configuration use the following function:

- IzotGoConfigured()

To create a network variable:

1. Declare the network variable as a standard variable in C.
2. Create an IzotDatapointDefinition structure for the network variable.
3. Initialize the IzotDatapointDefinition structure with the IzotDatapointSetup() and IzotDatapointFlags() functions.
4. To create a self-installed connection, update the IzotDatapointDefinition structure with the IzotDatapointBind() function.
5. Create the network variable with IzotRegisterStaticDatapoint(), supplying a pointer to the variable you created in step 1
    and the IzotDatapointDefinition structure you created and initialized in steps 2 through 4.

To update a network variable (which the DX stack API also calls a “datapoint”):

1. Configure the address table index for the network variable.
2. To update the network variable:
    a. Update the network variable value with a write to the network variable created in step 1.
    b. Propagate the network variable by calling either IzotPropagate() or IzotPropagateByIndex().

To poll a network variable call IzotPoll() or IzotPollByIndex().

To receive a network variable update:

1. Configure a received network variable update handler with IzotDatapointUpdateOccurredRegistrar().
2. Your received network variable update handler will be called for every received network variable update.
3. For each call to your received network variable update handler, the updated network variable will be identified.  Call the appropriate network variable update handler for each received network variable.  The handler reads the updated value from the network variable created in step 1.

To send an application message use the following function:

- Call IzotSendMsg()

To respond to a request application message use the following function:

- Call IzotSendResponse()

To receive an application message:

1. Configure an application message handler with IzotMsgArrivedRegistrar().
2. Your application message handler will be called for every received application message.
