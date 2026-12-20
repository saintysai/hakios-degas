"""Apply the M6 private inventory policy to M12 without changing earlier checkouts."""
import json
from unittest.mock import patch
from tools import m6_repo as base, m11_repo as prev

MANIFESTS = prev.MANIFESTS + ['reports/m12.sha256']
TEXT = (
    prev.TEXT
    .replace('(?:[1-9]|1[01])', '(?:[1-9]|1[0-2])')
    .replace(r'\.[chS]', r'\.(?:[chS]|dts|dtsi|config)')
)
PNG = prev.PNG | {'m12-degas-smp'}


def inventory():
    with patch.multiple(base, MANIFESTS=MANIFESTS, TEXT=TEXT, PNG=PNG):
        return base.inventory()


if __name__ == '__main__':
    print(json.dumps(inventory(), sort_keys=True))
