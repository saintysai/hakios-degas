"""Apply the M6 private inventory policy to M11 without changing earlier checkouts."""
import json
from unittest.mock import patch
from tools import m6_repo as base, m10_repo as prev

MANIFESTS = prev.MANIFESTS + ['reports/m11.sha256']
TEXT = prev.TEXT.replace('(?:[1-9]|10)', '(?:[1-9]|1[01])')
PNG = prev.PNG | {'m11-xnu-boot'}


def inventory():
    with patch.multiple(base, MANIFESTS=MANIFESTS, TEXT=TEXT, PNG=PNG):
        return base.inventory()


if __name__ == '__main__':
    print(json.dumps(inventory(), sort_keys=True))
