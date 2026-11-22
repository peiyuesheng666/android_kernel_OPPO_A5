import re
import struct
import subprocess
import tempfile
from pathlib import Path


def patch_board(blob, filename):
    filename.write_bytes(blob)

    def tool(name, *args):
        return subprocess.check_output([name, *args], text=True).strip()

    def get(node, prop, fmt='x'):
        return tool('fdtget', '-t', fmt, str(filename), node, prop)

    def put(node, prop, fmt, *values):
        tool('fdtput', '-t', fmt, str(filename), node, prop, *values)

    def create(node):
        tool('fdtput', '-c', str(filename), node)

    soc = '/soc'
    stock = soc + '/qcom,smem@86300000'
    wlan = soc + '/qcom,wcnss-wlan@0a000000'
    block = soc + '/a5-smsm-ipc@b011008'
    provider = soc + '/a5-smsm'
    apps = provider + '/apps@0'
    assert get(wlan, 'compatible', 's') == 'qcom,wcnss_wlan'
    assert get(soc, '#address-cells') == get(soc, '#size-cells') == '1'
    reg = get(stock, 'reg').split()
    assert reg[2:4] == ['b011008', '4']
    decompiled = subprocess.check_output(['dtc', '-q', '-I', 'dtb', '-O', 'dts', filename], text=True)
    maximum = max(int(v, 16) for v in re.findall(r'(?:linux,)?phandle\s*=\s*<0x([0-9a-f]+)>', decompiled))
    ipc, handle = (f'{maximum + n:x}' for n in (1, 2))
    create(block)
    put(block, 'compatible', 's', 'syscon')
    put(block, 'reg', 'x', *reg[2:4])
    put(block, 'phandle', 'x', ipc)
    create(provider)
    put(provider, 'compatible', 's', 'qcom,smsm')
    put(provider, '#address-cells', 'x', '1')
    put(provider, '#size-cells', 'x', '0')
    for host, remote, expected_bit in [(1, 'modem', 13), (2, 'adsp', 9), (3, 'wcnss', 19)]:
        edge = stock + '/qcom,smsm-' + remote
        assert get(edge, 'qcom,smsm-irq-offset') == '0'
        assert int(get(edge, 'qcom,smsm-irq-bitmask'), 16) == 1 << expected_bit
        put(provider, f'qcom,ipc-{host}', 'x', ipc, '0', f'{expected_bit:x}')
    create(apps)
    put(apps, 'reg', 'x', '0')
    put(apps, 'phandle', 'x', handle)
    put(apps, '#qcom,smem-state-cells', 'x', '1')
    put(wlan, 'qcom,smem-states', 'x', handle, 'a')
    put(wlan, 'qcom,smem-state-names', 's', 'tx-enable')
    assert get(wlan, 'qcom,smem-states') == f'{handle} a'
    assert get(provider, 'qcom,ipc-3') == f'{ipc} 0 13'
    return filename.read_bytes()


def patch_tail(tail):
    with tempfile.TemporaryDirectory() as tmp:
        at = 0
        parts = []
        for _ in range(2):
            magic, size = struct.unpack_from('>II', tail, at)
            assert magic == 0xd00dfeed and size > 300_000
            parts.append(patch_board(tail[at:at+size], Path(tmp) / 'board.dtb'))
            at += size
        assert struct.unpack_from('>II', tail, at) == (0xd00dfeed, 177)
        return b''.join(parts) + tail[at:]
