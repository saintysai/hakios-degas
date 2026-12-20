"""Apply the M6 private inventory policy to M10 without changing earlier checkouts."""
import json
from unittest.mock import patch
from tools import m6_repo as base, m9_repo as prev

MANIFESTS = prev.MANIFESTS + ['reports/m10.sha256']
TEXT = prev.TEXT.replace('[1-9]', '(?:[1-9]|10)').replace(r'\.[ch]', r'\.[chS]')
PNG = prev.PNG


def inventory():
    with patch.multiple(base, MANIFESTS=MANIFESTS, TEXT=TEXT, PNG=PNG):
        return base.inventory()


if __name__ == '__main__':
    print(json.dumps(inventory(), sort_keys=True))
