#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Stage exact A5 firmware inputs for the built-in LK boot profile."""
import argparse, hashlib, json
from pathlib import Path
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--vendor', type=Path, required=True)
p.add_argument('--out', type=Path, required=True)
a = p.parse_args()
vendor, out = a.vendor.resolve(), a.out.resolve()
manifest = json.loads(Path(__file__).with_name('gpu-firmware.json').read_text())
firmware = out/'a5-gpu-firmware'
for e in manifest['files']:
    source = (vendor/e['source']).resolve()
    target = firmware/e['name']
    assert source.is_relative_to(vendor) and target.resolve().is_relative_to(out)
    data = source.read_bytes()
    assert len(data) == e['bytes'] and hashlib.sha256(data).hexdigest() == e['sha256'], e['source']
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.is_file() or target.read_bytes() != data:
        target.write_bytes(data)
fragment = out/'a5-gpu-firmware.fragment'
text = 'CONFIG_EXTRA_FIRMWARE=' + json.dumps(' '.join(e['name'] for e in manifest['files'])) + '\nCONFIG_EXTRA_FIRMWARE_DIR=' + json.dumps(str(firmware)) + '\n'
if not fragment.is_file() or fragment.read_text() != text:
    fragment.write_text(text)
(out/'a5-gpu-firmware-inputs.json').write_text(json.dumps(manifest, indent=2)+'\n')
print('Verified', len(manifest['files']), 'A5 GPU firmware inputs')
