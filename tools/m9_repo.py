"""Apply the M6 private inventory policy to M9 without changing earlier checkouts."""
import json
from unittest.mock import patch
from tools import m6_repo as base, m8_repo as prev

MANIFESTS = prev.MANIFESTS + ['reports/m9.sha256']
TEXT = prev.TEXT.replace('[1-8]', '[1-9]')
PNG = prev.PNG | {'m9-chooser'}


def inventory():
    with patch.multiple(base, MANIFESTS=MANIFESTS, TEXT=TEXT, PNG=PNG):
        return base.inventory()


if __name__ == '__main__':
    print(json.dumps(inventory(), sort_keys=True))
