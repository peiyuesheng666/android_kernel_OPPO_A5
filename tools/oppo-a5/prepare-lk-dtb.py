#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Expose the complete disabled A5 vendor DT graph to LK's stock overlays.

This changes no active ACK device. Numeric phandles and vendor properties
survive unchanged except the disabled KGSL discovery alias described below. The real vendor /soc stays at its firmware path
but is disabled for Linux, whose hardware uses upstream /soc@0 bindings.
"""
import argparse
from pathlib import Path
import struct

def read_fdt(data):
    magic, size, off_tree, off_strings, off_reserve, version, last, cpu, string_size, tree_size = struct.unpack_from('>10I', data)
    assert magic == 0xd00dfeed and size == len(data) and version == 17
    strings = data[off_strings:off_strings + string_size]
    pos = off_tree
    def node():
        nonlocal pos
        assert struct.unpack_from('>I', data, pos)[0] == 1
        pos += 4
        end = data.index(0, pos)
        result = {'name': data[pos:end].decode(), 'props': {}, 'children': {}}
        pos = (end + 4) & ~3
        while True:
            token = struct.unpack_from('>I', data, pos)[0]
            if token == 1:
                child = node()
                assert child['name'] not in result['children']
                result['children'][child['name']] = child
            elif token == 2:
                pos += 4
                return result
            elif token == 3:
                length, name_offset = struct.unpack_from('>2I', data, pos + 4)
                name = strings[name_offset:strings.index(0, name_offset)].decode()
                assert name not in result['props']
                result['props'][name] = data[pos + 12:pos + 12 + length]
                pos = (pos + 12 + length + 3) & ~3
            elif token == 4:
                pos += 4
            else:
                raise ValueError((pos, token))
    root = node()
    assert root['name'] == '' and struct.unpack_from('>I', data, pos)[0] == 9
    end = off_reserve
    while data[end:end + 16] != bytes(16):
        end += 16
    return root, data[off_reserve:end + 16], cpu

def write_fdt(root, reservations, cpu):
    names, strings, tree = {}, bytearray(), bytearray()
    def word(*values):
        return struct.pack('>' + 'I' * len(values), *values)
    def node(n):
        tree.extend(word(1) + n['name'].encode() + b'\0')
        tree.extend(bytes((-len(tree)) % 4))
        for name, value in n['props'].items():
            if name not in names:
                names[name] = len(strings)
                strings.extend(name.encode() + b'\0')
            tree.extend(word(3, len(value), names[name]) + value)
            tree.extend(bytes((-len(tree)) % 4))
        for child in n['children'].values():
            node(child)
        tree.extend(word(2))
    node(root)
    tree.extend(word(9))
    off_tree = 40 + len(reservations)
    off_strings = off_tree + len(tree)
    return word(0xd00dfeed, off_strings + len(strings), off_tree, off_strings, 40,
                17, 16, cpu, len(strings), len(tree)) + reservations + tree + strings

def prepare(source, output):
    root, reservations, cpu = read_fdt(source.read_bytes())
    contract = root['children']['a5-lk-firmware']
    assert contract['props']['status'] == b'disabled\0'
    assert 'soc' not in root['children'] and 'soc@0' in root['children']
    vendor_soc = contract['children'].pop('soc')
    # Early IRQ/clocksource discovery scans matching nodes globally and does
    # not inherit a disabled parent's status. Disable every retained firmware
    # node itself so its GIC/timer cannot claim the active ACK hardware first.
    def disable_firmware(node):
        node['props']['status'] = b'disabled\0'
        for child in node['children'].values():
            disable_firmware(child)
    disable_firmware(vendor_soc)
    # MSM add_gpu_components() takes only the FIRST matching GPU node and
    # checks availability afterwards. The disabled firmware /soc must precede
    # /soc@0 for LK path lookup, so its KGSL alias otherwise hides ACK Adreno.
    # Keep LK paths, symbols, phandles and hardware data; only hide this inert
    # placeholder from Linux's global GPU compatible search when GPU is active.
    ack_gpu = root['children']['soc@0']['children']['gpu@1c00000']
    if ack_gpu['props'].get('status', b'okay\0') in (b'okay\0', b'ok\0'):
        legacy_gpu = vendor_soc['children']['qcom,kgsl-3d0@1c00000']
        assert legacy_gpu['props']['status'] == b'disabled\0'
        assert legacy_gpu['props']['compatible'] == b'qcom,kgsl-3d0\0qcom,kgsl-3d\0'
        legacy_gpu['props']['compatible'] = b'oppo,pbam00-lk-kgsl-placeholder\0'
    # libfdt permits a unit address to be omitted in a path. Put exact /soc
    # first so firmware /soc lookups cannot resolve to ACK /soc@0 instead.
    # thermal_of scans the first node NAMED thermal-zones globally, even
    # under disabled firmware /soc. Put the active root zone table first.
    # No paths, phandles, symbols or thermal properties change. Firmware
    # /soc still precedes /soc@0, preserving LK's unit-address-free lookup.
    zones = root['children'].pop('thermal-zones')
    root['children'] = {'thermal-zones': zones, 'soc': vendor_soc, **root['children']}
    symbols = root['children']['__symbols__']['props']
    aliases = {}
    for name, value in list(symbols.items()):
        path = value.decode().rstrip('\0')
        if path == '/a5-lk-firmware/soc' or path.startswith('/a5-lk-firmware/soc/'):
            path = path[len('/a5-lk-firmware'):]
            symbols[name] = path.encode() + b'\0'
        if name.startswith('a5_lk_') and name != 'a5_lk_contract':
            target = root
            for part in path.strip('/').split('/'):
                target = target['children'][part]
            assert len(target['props']['phandle']) == 4
            aliases[name[len('a5_lk_'):]] = path.encode() + b'\0'
    assert len(aliases) > 700
    symbols.update(aliases)
    result = write_fdt(root, reservations, cpu)
    again, actual_reservations, actual_cpu = read_fdt(result)
    assert again == root and actual_reservations == reservations and actual_cpu == cpu
    output.write_bytes(result)
    print(f'Prepared {output}: {len(aliases)} real vendor symbols; legacy /soc disabled, ACK /soc@0 unchanged')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    prepare(args.source, args.output)
