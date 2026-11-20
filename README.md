<!---

Copyright (C) 2026 Intel Corporation

SPDX-License-Identifier: MIT

-->

# Intel(R) XPU Manager and XPU System Management Interface
Intel(R) XPU Manager is a free and open-source tool for monitoring and managing Intel Data Center GPUs.
It is designed to simplify administration, and to help in improving device utilization and maximizing their reliability and uptime.
Intel(R) XPU System Management Interface (XPU-SMI) is a command line interface (CLI) to manage GPUs locally.

## Table of Contents

- [Intel(R) XPU Manager features](#intelr-xpu-manager-features)
- [SMI output examples](#smi-output-examples)
  - [Default xpu-smi output](#default-xpu-smi-output)
  - [Running xpu-smi discovery](#running-xpu-smi-discovery)
- [How to get XPU Manager](#how-to-get-xpu-manager)
  - [Install XPUM](#install-xpum)
  - [Windows CLI tools](#windows-cli-tools)
  - [GPU info exporter (xpumd)](#gpu-info-exporter-xpumd)
- [Supported Devices](#supported-devices)
- [Supported OSes](#supported-oses)
- [Runtime Dependencies](#runtime-dependencies)
- [Release cadence](#release-cadence)
- [Documentation](#documentation)

## Intel(R) XPU Manager features

* Administration:
	* GPU discovery and information - name, model, serial, stepping, location, frequency, memory capacity, firmware version
	* GPU topology
	* GPU Firmware updating, including GPU GFX firmware and AMC (Add-in card Management Controller) firmware updating. 
	* GPU crash log management (Linux only) - enable, disable, trigger, clear, and extract Intel Crash Log records via the `iclg` utility
* Monitoring:
	* GPU telemetry – utilization, power, frequency, temperature, fabric speed, memory throughput, errors
	* GPU health – temperature, power, frequency
	* [GPU metric exporter daemon](xpumd/README.md)
* Configuration:
	* GPU Settings - GPU power limits, frequency range, standby mode, scheduler mode, ECC On/Off, fabric port status
 
## SMI output examples

Some fields in the `xpu-smi` output example below may vary depending on platform used.

### Default xpu-smi output

```
$ xpu-smi
+----------------------------------------------+----------------------------+------------------------+
|                     Intel XPU-SMI v2.0    KMD Version: xeb_v7.1.4.31_260728.26                     |
|                            UMD Version: 1.3.36012    Level Zero: 1.27.0                            |
+----------------------------------------------+----------------------------+------------------------+
| GPU  Name                    Persistence-M   | Bus-Id            Disp.A   |   Volatile Uncorr. ECC |
| Fan  Temp  Pwr:Usage/Cap                     | Memory-Usage               |   GPU-Util  Compute M. |
+----------------------------------------------+----------------------------+------------------------+
|   0  Arc B580                Off             | 0000:03:00.0      Off      |               Disabled |
| N/A    25C  66W / 380W                       | 239MiB / 12216MiB          |      0%        Default |
+----------------------------------------------+----------------------------+------------------------+

+-------+-----------+--------+----------------+------------------------------------------------------+
| Processes:                                                                                         |
|   GPU         PID    Type    Process Name                                         GPU Memory Usage |
+-------+-----------+--------+----------------+------------------------------------------------------+
|     0     2874292     C      xpu-smi                                                       206 MiB |
+-------+-----------+--------+----------------+------------------------------------------------------+
```
With the in-tree kernel driver, which declares no release version, KMD Version
shows the kernel version instead, marked as in-tree:

```
|                       Intel XPU-SMI v2.0    KMD Version: 6.8.0-45 (in-tree)                        |
```

### Running xpu-smi discovery

```
$ xpu-smi discovery -d 0
+-----------+--------------------------------------------------------------------------------------+
| Device ID | Device Information                                                                   |
+-----------+--------------------------------------------------------------------------------------+
| 0         | Device Type: GPU                                                                     |
|           | Device Name: Intel(R) Arc(TM) B580 Graphics                                          |
|           | Device State: normal                                                                 |
|           | PCI Device ID: 0xe20b                                                                |
|           | Vendor Name: Intel(R) Corporation                                                    |
|           | SOC UUID: 00000000-0000-0003-0000-0000e20b8086                                       |
|           | Serial Number: unknown                                                               |
|           | Core Clock Rate: 2850 MHz                                                            |
|           | Stepping: A0                                                                         |
|           | SKU Type: Production ES                                                              |
|           |                                                                                      |
|           | UMD Version: 1.3.36012                                                               |
|           | KMD Version: xeb_v7.1.4.31_260728.26                                                 |
|           | Kernel Version: 6.19.0-rc6                                                           |
|           | GFX Firmware Name: GFX                                                               |
|           | GFX Firmware Version:                                                                |
|           | GFX Firmware Status: normal                                                          |
|           | GFX Data Firmware Name: GFX_DATA                                                     |
|           | GFX Data Firmware Version: Major : , OEM Manufacturing Data : , Major VCN :          |
|           |                                                                                      |
|           | PCI BDF Address: 0000:03:00.0                                                        |
|           | PCI Slot: PCIEx16(G5)                                                                |
|           | PCIe Generation: 4                                                                   |
|           | PCIe Max Link Width: 8                                                               |
|           | PCIe Max Bandwidth: 15.75 GB/s                                                       |
|           |                                                                                      |
|           | Memory Physical Size: 12216.00 MiB                                                   |
|           | Max Mem Alloc Size: 11605.20 MiB                                                     |
|           | ECC State: disabled                                                                  |
|           | Number of Memory Channels: 12                                                        |
|           | Memory Bus Width: 384                                                                |
|           | Max Hardware Contexts: 65536                                                         |
|           | Max Command Queue Priority: 0                                                        |
|           |                                                                                      |
|           | Number of EUs: 160                                                                   |
|           | Number of Tiles: 1                                                                   |
|           | Number of Slices: 5                                                                  |
|           | Number of Sub Slices per Slice: 4                                                    |
|           | Number of Threads per EU: 8                                                          |
|           | Physical EU SIMD Width: 16                                                           |
|           | Number of Media Engines: 2                                                           |
|           | Number of Media Enhancement Engines: 2                                               |
+-----------+--------------------------------------------------------------------------------------+
```

 
## How to get XPU Manager

### Install XPUM

The following instructions apply to Ubuntu (using APT).

Because a Linux distribution may not ship all the driver packages required by
XPUM, or may ship versions older than required, first configure your APT
repositories to add the `kobuk-team/intel-graphics` PPA, as explained in the
"Installing packages from the Intel PPA" section of the
[Intel GPU driver documentation](https://dgpu-docs.intel.com/installation-guides/installing-packages-from-the-intel-ppa.html).
This PPA provides both the Intel GPU driver packages and `xpu-smi`.

**Option 1: Install from Intel package repository**

Install `xpu-smi` and its (driver) dependencies:
```
sudo apt install xpu-smi
```

> **Note:** The version published in the Kobuk PPA may lag the
> [GitHub releases](https://github.com/intel/xpumanager/releases) by a few weeks,
> so this method may not install the most recent build. If you need a release
> immediately after it is published, use Option 2 below.

**Option 2: Install from releases page**

Download XPUM packages (relevant for the host distro) from the [releases page](https://github.com/intel/xpumanager/releases).

Install them:
```
sudo apt install ./xpu-smi_*.deb
```

Installing from the local `.deb` path with `apt` resolves the driver
dependencies automatically. If needed, they can also be installed explicitly:
```
sudo apt install libhwloc15 libpciaccess0 libigsc1 libze1 libze-intel-gpu1
```

Use `libigsc1` 1.1.0 or newer. Level Zero reads the GPU firmware versions through
it, and older releases cannot find the firmware interface of some GPUs, so
`xpu-smi discovery` shows their GFX firmware versions empty and, when run as root,
prints an error that names the device and its MEI node.

**Troubleshooting**

Installation may fail if the driver packages are too old for this version of XPUM. A newer version may be available from the [Kobuk staging repository](https://launchpad.net/~kobuk-team/+archive/ubuntu/intel-graphics-staging).

If that does not help, run the following to fix broken dependencies:
```
sudo apt --fix-broken install
```

File a ticket: https://github.com/intel/xpumanager/issues

### Windows CLI tools
Latest installers / binaries can be downloaded from the XPUM [release page](https://github.com/intel/xpumanager/releases).

### GPU info exporter (xpumd)
XPUM Daemon is available as a container image, please see [`xpumd` README](xpumd/README.md).

## Supported Devices

* Intel(R) Arc Pro Series GPU ([GPU Driver Installation Guides](https://dgpu-docs.intel.com/installation-guides/index.html))
 
## Supported OSes

* XPU-SMI
	* Ubuntu 24.04.3, Ubuntu 26.04
	* Windows Server 2022 and 2025 (limited features only: GPU device info, GPU telemetry, GPU firmware update and GPU configuration)

## Runtime Dependencies

For Ubuntu 22.04 and later, required Intel drivers can be installed from the [Intel package repositories](https://dgpu-docs.intel.com/) 

Dependency releases:

 - [LevelZero Loader](https://github.com/oneapi-src/level-zero/releases) (v1.27.0 or later) and [Intel Graphics Compute Runtime](https://github.com/intel/compute-runtime/releases)
 - [meetee](https://github.com/intel/metee/releases)
 - [IGSC](https://github.com/intel/igsc/releases)
 - [CLI11](https://github.com/CLIUtils/CLI11/releases) (v2.6.2 or later)

 System packages:

For system package dependencies, please refer to [Prerequisites](./BUILDING.md#prerequisites)

## Release cadence

XPU Manager uses [semantic versioning](https://semver.org/) in the form `MAJOR.MINOR.PATCH`.

- Minor versions are released periodically as new features and platform support are stabilized.
- Patch versions are released as needed for critical fixes and security updates.

## Documentation

* Usage: refer to the generated [XPU-SMI documentation](https://intel.github.io/xpumanager/) for command reference and usage details.
* Building: refer to [Building XPU Manager Installer](./BUILDING.md) to build XPU-SMI installer packages.
* Contributions: Please refer to [CONTRIBUTING](./CONTRIBUTING.md)
* Issues: when reporting issues, please use the suggested templates: https://github.com/intel/xpumanager/issues

  
