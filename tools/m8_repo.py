"""Apply the M6 private inventory policy to M8 without changing earlier checkouts."""
import json
from unittest.mock import patch
from tools import m6_repo as base, m7_repo as prev

MANIFESTS = prev.MANIFESTS + ['reports/m8.sha256']
TEXT = prev.TEXT.replace('[1-7]', '[1-8]')
PNG = prev.PNG | {'m8-cfgtable'}


def inventory():
    with patch.multiple(base, MANIFESTS=MANIFESTS, TEXT=TEXT, PNG=PNG):
        return base.inventory()


if __name__ == '__main__':
    print(json.dumps(inventory(), sort_keys=True))
