#!/usr/bin/env python3
#
# Copyright (c) 2026 Serialcomms (GitHub).
#
# SPDX-License-Identifier: BSD-3-Clause
#
# Flash and RAM by group of object files, from a GNU ld map (the .elf.map
# the Pico SDK writes beside each .elf).
#
#   lib_pico_ipv4/tools/map_footprint.py build/ncm_webpage.elf.map
#   lib_pico_ipv4/tools/map_footprint.py --files build/ncm_webpage.elf.map    # each object file
#
# Flash is what is stored: code, constants and the initial values of data.
# RAM is data and bss. The heap and stacks belong to no object file and are
# not counted.

import re
import sys
from collections import defaultdict

FLASH_BASE, RAM_BASE = 0x10000000, 0x20000000

# First match wins: (group, pattern on the object file's path)
GROUPS = [
    ("lwIP: TCP", r"lwip/src/core/tcp"),
    ("lwIP: IPv4, ARP, ICMP, IGMP", r"lwip/src/core/ipv4/(ip4|ip4_addr|ip4_frag|etharp|icmp|igmp)\.c|lwip/src/netif/ethernet\.c|lwip/src/core/(ip|inet_chksum)\.c"),
    ("lwIP: UDP", r"lwip/src/core/udp\.c"),
    ("lwIP: DHCP", r"lwip/src/core/ipv4/(dhcp|acd|autoip)\.c"),
    ("lwIP: DNS", r"lwip/src/core/dns\.c"),
    ("lwIP: SNTP", r"lwip/src/apps/sntp"),
    ("lwIP: mDNS", r"lwip/src/apps/mdns"),
    ("lwIP: buffers, pools, timers, netif", r"lwip/src/core/"),
    ("lwIP: other", r"/lwip/|pico_lwip"),
    ("lwIP glue (lib_pico_usb)", r"usb_ncm_lwip"),
    ("ipv4: TCP", r"lib_pico_ipv4/tcp/"),
    ("ipv4: IPv4, ARP, ICMP, IGMP, stack", r"lib_pico_ipv4/core/ipv4_(ip|arp|icmp|ethernet|multicast|stack|checksum|context|output|link_watch)"),
    ("ipv4: UDP", r"lib_pico_ipv4/core/ipv4_udp"),
    ("ipv4: DHCP", r"lib_pico_ipv4/dhcp/"),
    ("ipv4: DNS", r"lib_pico_ipv4/dns/ipv4_dns\.c"),
    ("ipv4: DNS message (shared with mDNS)", r"lib_pico_ipv4/dns/ipv4_dns_message"),
    ("ipv4: SNTP", r"lib_pico_ipv4/sntp/"),
    ("ipv4: mDNS", r"lib_pico_ipv4/mdns/"),
    ("ipv4: sockets", r"lib_pico_ipv4/sockets/"),
    ("ipv4: NCM binding", r"lib_pico_ipv4/usb/|ipv4_usb_ncm"),
    ("ipv4: other", r"/lib_pico_ipv4/"),
    ("USB device stack (lib_pico_usb)", r"/lib_pico_usb/"),
    # An example's own files, and the files it shares from examples/common,
    # which CMake may name CMakeFiles/<target>.dir/__/common/led.c.o
    ("application", r"/examples/|CMakeFiles/[^/]+\.dir/[^/]+\.o|CMakeFiles/[^/]+\.dir/(__/)+common/"),
    ("Pico SDK", r"pico-sdk|pico_sdk"),
    ("C library and compiler", r"libc|libgcc|libm|libnosys|newlib|arm-none-eabi"),
]

# Reserved by the linker script, whatever file the map names
NOT_OBJECTS = (".heap", ".stack_dummy", ".stack1_dummy")

ENTRY = re.compile(r"^ (\S+)\s+(0x[0-9a-f]+)\s+(0x[0-9a-f]+)\s+(\S.*)$")
NAME_ONLY = re.compile(r"^ (\.\S+|COMMON)$")
OUTPUT = re.compile(r"^(\.[\w.]+)")


RELAXED = re.compile(r"^\s+(0x[0-9a-f]+) \(size before relaxing\)")


def raw_entries(path):
    """[output section, address, size, object file, size before relaxing or None] for each input section"""
    lines = open(path, errors="replace").read().split("\n")
    start = next(i for i, line in enumerate(lines) if line.startswith("Linker script and memory map"))
    found = []
    output = None
    pending = None

    for line in lines[start:]:
        if pending is not None:
            line, pending = " " + pending + " " + line.strip(), None

        match = OUTPUT.match(line)
        if match:
            output = match.group(1)
            continue

        if NAME_ONLY.match(line):
            pending = line.strip()
            continue

        match = RELAXED.match(line)
        if match and found:
            found[-1][4] = int(match.group(1), 16)
            continue

        match = ENTRY.match(line)
        if match and output is not None and match.group(1) != "*fill*":
            found.append([output, int(match.group(2), 16), int(match.group(3), 16), match.group(4), None,
                          match.group(1)])

    return found


MERGEABLE = re.compile(r"\.(str\d*\.\d+|cst\d+)$")


def merge_kind(entry):
    match = MERGEABLE.search(entry[5])
    return (entry[0], match.group(1)) if match else None


def share_merged_constants(found):
    """The linker merges string constants of a kind into one block. The map
    gives the block's size to its first contributor, marked with the size
    it had before, and lists the rest with the sizes they came in with and
    no space of their own. Share the block among them all in proportion."""
    groups = {}

    for entry in found:
        kind = merge_kind(entry)

        if kind is not None and entry[4] is not None:
            groups[kind] = [entry]
        elif kind in groups:
            groups[kind].append(entry)

    for group in groups.values():
        merged = group[0][2]
        before = [group[0][4]] + [entry[2] for entry in group[1:]]

        for entry, size in zip(group, before):
            entry[2] = merged * size / sum(before)


def entries(path):
    """(output section, address, size, object file) for each input section"""
    found = raw_entries(path)
    share_merged_constants(found)
    return [tuple(entry[:4]) for entry in found]


def group_of(obj):
    for name, pattern in GROUPS:
        if re.search(pattern, obj):
            return name
    return "linker"


def short_name(obj):
    match = re.search(r"([^/()]+\.(?:c|S|cpp))\.o(?:bj)?\)?$", obj)
    return match.group(1) if match else obj.split("/")[-1]


def totals(path, by_file):
    flash, ram = defaultdict(int), defaultdict(int)

    for output, address, size, obj in entries(path):
        if size == 0 or address == 0 or output in NOT_OBJECTS:
            continue

        key = group_of(obj) + (": " + short_name(obj) if by_file else "")

        if FLASH_BASE <= address < RAM_BASE:
            flash[key] += size
        elif address >= RAM_BASE:
            ram[key] += size
            if output == ".data":           # initial values are stored in flash
                flash[key] += size

    return flash, ram


def main():
    by_file = "--files" in sys.argv
    path = [a for a in sys.argv[1:] if not a.startswith("--")][0]
    flash, ram = totals(path, by_file)
    keys = sorted(set(flash) | set(ram), key=lambda k: -(flash[k] + ram[k]))

    print(f"{'':45} {'flash':>8} {'RAM':>8}")
    for key in keys:
        print(f"{key:45} {round(flash[key]):8} {round(ram[key]):8}")
    print(f"{'total':45} {round(sum(flash.values())):8} {round(sum(ram.values())):8}")


if __name__ == "__main__":
    main()
