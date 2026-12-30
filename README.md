<div align="center">

<h1 align="center">VirtualBox + VBoxVMI</h1>

**Look inside a running VM from the outside.**<br>
A VirtualBox fork with a virtual machine introspection (VMI) API: read, trap and hide, with no agent in the guest.

[![Protocol](https://img.shields.io/badge/VBoxVMI_protocol-v12-6f42c1)](doc/technical/VBoxVMI-protocol.md)
[![Host](https://img.shields.io/badge/host-Linux_%7C_Windows-fcc624?logo=linux&logoColor=black)](#requirements-and-limits)
[![CPU](https://img.shields.io/badge/CPU-Intel_VT--x-0071c5)](#requirements-and-limits)
[![Status](https://img.shields.io/badge/status-experimental-orange)](#requirements-and-limits)
[![License](https://img.shields.io/badge/license-GPL--3.0-blue)](COPYING)
[![Last commit](https://img.shields.io/github/last-commit/Wenzel/virtualbox/vmi/vboxvmi)](https://github.com/Wenzel/virtualbox/commits/vmi/vboxvmi)
[![Stars](https://img.shields.io/github/stars/Wenzel/virtualbox?style=flat)](https://github.com/Wenzel/virtualbox)

[Features](#features) • [How it fits together](#how-it-fits-together) • [Quick start](#quick-start) • [Limits](#requirements-and-limits) • [Docs](#documentation-and-links)

</div>

> [!IMPORTANT]
> Unofficial and experimental. This project is not affiliated with or endorsed by Oracle. For the regular product, go to [virtualbox.org](https://www.virtualbox.org/).

## What is this?

This fork adds two ways to inspect and control a VM from another process on the host:

- **VBoxVMI**: an introspection server inside the VM process. Tools connect over a Unix socket (a named pipe on Windows) to read and change guest state, and to stop a vCPU when something interesting happens.
- **`IMachineDebugger`, completed**: the memory and register-write methods that upstream VirtualBox declares but does not implement.

You normally use them through [libmicrovmi](https://github.com/Wenzel/libmicrovmi), [LibVMI](https://github.com/Wenzel/libvmi/tree/libmicrovmi) or [DRAKVUF](https://github.com/Wenzel/drakvuf), which has been run on Linux and Windows 11 guests.

## Features

| | VBoxVMI |
|---|---|
| **Guest state** | Batched physical memory read and write, RAM ranges, full vCPU register set, vCPU count, pause and resume |
| **Execution events** | int3 breakpoints, single-step, CPUID, debug exceptions (#DB) |
| **Register events** | Writes to CR0, CR3, CR4 and to chosen MSRs, reported before they take effect |
| **Memory events** | Read, write and execute restrictions per 4 KiB guest page |
| **Event replies** | Continue, reinject, emulate the instruction, emulate without its writes, supply the data it reads, or supply the instruction itself |
| **Memory views** | Up to 16 per VM, each with its own EPT roots, page restrictions and page remaps |
| **Hidden pages** | Pages the guest cannot see, used as remap targets, for example for stealth breakpoints |
| **Injection** | Page faults (#PF) into a stopped vCPU |

Only the vCPU that raised an event stops; the others keep running. When a client disconnects or crashes, the server removes its intercepts and views and releases the vCPUs it stopped.

## How it fits together

```mermaid
flowchart TD
    D["DRAKVUF"] --> L["LibVMI"]
    L --> M["libmicrovmi"]
    M --> RV["rs-vboxvmi"]
    M --> RA["rs-vboxapi"]
    subgraph FORK["This repository"]
        S["VBoxVMI server"] --> V["VirtualBox VMM"]
        I["IMachineDebugger API"] --> V
    end
    RV -- "Unix socket or named pipe, one per VM" --> S
    RA -- "VirtualBox C API" --> I
    V --> G["Guest VM"]
```

| Branch | Content |
|---|---|
| [`vmi/vboxvmi`](https://github.com/Wenzel/virtualbox/tree/vmi/vboxvmi) | VBoxVMI plus the `IMachineDebugger` work. **Start here.** |
| [`vmi/machinedebugger`](https://github.com/Wenzel/virtualbox/tree/vmi/machinedebugger) | Only the `IMachineDebugger` work, meant for upstream |
| [`main`](https://github.com/Wenzel/virtualbox/tree/main) | Unmodified upstream VirtualBox |

## Requirements and limits

| | |
|---|---|
| **Host OS** | Linux. Windows (x86-64) support is new and has no packages yet, see [libmicrovmi#367](https://github.com/Wenzel/libmicrovmi/issues/367) |
| **CPU** | Intel VT-x with nested paging. On AMD-V and NEM, every event except int3 is refused, and so are memory views ([drakvuf#17](https://github.com/Wenzel/drakvuf/issues/17)) |
| **Base version** | VirtualBox development tree, 7.2.97 |
| **Access** | One client per VM, running as the same user as the VM |
| **Debugger** | Intercepts and the VirtualBox debugger exclude each other |
| **Packages** | Headless `.deb` packages for Ubuntu 24.04 and 26.10, attached to the [releases](https://github.com/Wenzel/virtualbox/releases) |

## Quick start

**1. Build.** Install the [Linux build prerequisites](https://www.virtualbox.org/wiki/Linux%20build%20instructions) first. This is a headless development build, run from the output directory:

```bash
git clone --branch vmi/vboxvmi https://github.com/Wenzel/virtualbox.git
cd virtualbox
./configure --disable-hardening --disable-qt --build-headless
source ./env.sh
kmk all VBOX_WITH_ADDITIONS=
```

**2. Load the kernel module**, and make sure your user can read and write `/dev/vboxdrv`:

```bash
cd out/linux.amd64/release/bin/src
make && sudo make install
sudo modprobe vboxdrv
cd ..
```

> [!WARNING]
> `--disable-hardening` is for development only. Do not redistribute such a build.

**3. Enable VBoxVMI** on a VM, before starting it. It is off by default:

```bash
./VBoxManage setextradata <vm> VBoxInternal/VMI/Enabled 1
./VBoxManage startvm <vm> --type headless
```

| Optional key | Meaning |
|---|---|
| `VBoxInternal/VMI/SocketPath` | Absolute socket path. Default: `<VirtualBox user home>/vmi/<VM UUID>.sock`. On Windows a pipe name, default: `\\.\pipe\VBoxVMI-<VM UUID>` |
| `VBoxInternal/VMI/HiddenPages` | Number of hidden pages to reserve. Default: 0. Changing it invalidates existing saved states and snapshots |

**4. Connect** with a [libmicrovmi](https://github.com/Wenzel/libmicrovmi/tree/dev) example:

```bash
git clone --branch dev https://github.com/Wenzel/libmicrovmi.git
cd libmicrovmi
cargo build --features virtualbox-vmi --examples
./target/debug/examples/mem-dump --vbox_vmi ~/.config/VirtualBox/vmi/<vm-uuid>.sock
```

The [libmicrovmi driver page](https://github.com/Wenzel/libmicrovmi/blob/dev/doc/src/reference/drivers/virtualbox.md) covers the rest, including the stealth breakpoint example and how to run DRAKVUF.

## Documentation and links

**In this repository**
- [VBoxVMI protocol](doc/technical/VBoxVMI-protocol.md): the wire format, for writing a client
- [VBoxVMI design notes](doc/technical/VBoxVMI-design.md): how the server works, and why
- [`VMIR3.cpp`](src/VBox/VMM/VMMR3/VMIR3.cpp) and [`vmi.h`](include/VBox/vmm/vmi.h): the server and its message definitions

**Clients and tools**
- [libmicrovmi](https://github.com/Wenzel/libmicrovmi/tree/dev): hypervisor-agnostic VMI library in Rust, with C and Python bindings. The VirtualBox driver is on `dev` ([PR #365](https://github.com/Wenzel/libmicrovmi/pull/365))
- [rs-vboxvmi](https://github.com/Wenzel/rs-vboxvmi/tree/memory-views): VBoxVMI client in Rust (protocol v12 is on the `memory-views` branch)
- [rs-vboxapi](https://github.com/Wenzel/rs-vboxapi): `IMachineDebugger` client in Rust
- [LibVMI fork](https://github.com/Wenzel/libvmi/tree/libmicrovmi): LibVMI on top of libmicrovmi
- [DRAKVUF fork](https://github.com/Wenzel/drakvuf): progress is in the [tracker](https://github.com/Wenzel/drakvuf/issues/25)

**Report issues** in [libmicrovmi](https://github.com/Wenzel/libmicrovmi/issues), not to Oracle: this repository has no issue tracker.

## License and trademarks

This is a modified version of VirtualBox, changed since October 2026. Like the original, it is released under the GNU General Public License v3.0: see [COPYING](COPYING), which also covers the parts under other licenses. The original code is Copyright (C) Oracle and/or its affiliates.

Oracle and VirtualBox are trademarks of Oracle and/or its affiliates. They are used here only to identify the software this fork is based on.

<details>
<summary><b>Upstream VirtualBox README</b></summary>

<br>

# Oracle VirtualBox

VirtualBox is a general-purpose full virtualization software for x86_64
hardware (with version 7.1 additionally for macOS/Arm), targeted at laptop,
desktop, server and embedded use.

It features a very user friendly graphical user interface and is available for
many popular operating systems (Linux, Windows, macOS and Solaris). Flexible
networking setup and interactive performance are the strong points.

Anyone with the need to run multiple operating systems simultaneously with some
basic knowledge about PCs and operating system installation can use it to
reduce effort with a large number of tasks including software testing.

## Getting started

VirtualBox is a complex product with multiple dependencies, some of them
specific to the operating system on which you want to run it.

The basics for building VirtualBox are described on the [build
instructions](https://www.virtualbox.org/wiki/Build_instructions) page.

## Documentation

The [VirtualBox User
Guide](https://docs.oracle.com/en/virtualization/virtualbox/index.html)
contains all information relevant for users, including the product features and
their configuration.

For developers it is recommended to start with the [technical
documentation](https://www.virtualbox.org/wiki/Technical_documentation) which
contains links to a broad collection of pages related to development, covering
many aspects of the project and its features.

## Examples

Tutorials on how to install and use Oracle VirtualBox are available at
[Learn to Install Oracle VirtualBox and Run Virtual Machines](https://blogs.oracle.com/linux/post/learn-to-install-oracle-virtualbox-and-run-virtual-machines)
and [Use Oracle VirtualBox on Oracle Linux](https://docs.oracle.com/en/learn/ol-vbox/index.html).

## Help

Oracle customers with a support contract covering Oracle VirtualBox should
reach out to [Oracle Support](https://www.oracle.com/support/).

Everyone can use the [VirtualBox Forums](https://forums.virtualbox.org/)
for questions about the product or discussing its functionality. Open an [issue](https://github.com/VirtualBox/virtualbox/issues)
for bug reports or request for enhancements. Report a security vulnerability
according to the [Reporting Vulnerabilities Guide](https://www.oracle.com/corporate/security-practices/assurance/vulnerability/reporting.html).

## Contributing

This project welcomes contributions from the community. Before submitting a
pull request, please [review our contribution guide](./CONTRIBUTING.md)

## Security

Please consult the [security guide](./SECURITY.md) for our responsible security vulnerability disclosure process.

## License

The correct copyright notice format for both documentation and software is

    Copyright (C) [year-]year Oracle and/or its affiliates.

    This file is part of VirtualBox base platform packages, as
    available from https://www.virtualbox.org.

    This program is free software; you can redistribute it and/or
    modify it under the terms of the GNU General Public License
    as published by the Free Software Foundation, in version 3 of the
    License.

    This program is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, see <https://www.gnu.org/licenses>.

You must include the year the content was first released (on any platform) and
the most recent year in which it was revised:

    Copyright (C) 2025 Oracle and/or its affiliates.

Released under the GNU General Public License v3.0 as shown at
[COPYING](./COPYING) which contains clarifications regarding allowed licenses
for other code using parts of the project which are covered by multiple
licenses.

</details>
