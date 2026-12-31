"""Check the actual signed read-only and active AMD personalities."""
from pathlib import Path
import plistlib
import sys

probe, active = sys.argv[1:]
for bundle, name in [(probe, 'OpenUSB4AMD'), (active, 'PhoenixLab')]:
    info = plistlib.loads((Path(bundle) / 'Contents/Info.plist').read_bytes())
    entry = info['IOKitPersonalities'][name]
    assert 'IOPCISecondaryMatch' not in entry
    assert entry['IOPCIPrimaryMatch'].split() == ['0x16681022', '0x16691022']
    assert entry['IOPCIClassMatch'] == '0x0c034000&0xffffff00'
    print(name, 'PCI matching passed')
