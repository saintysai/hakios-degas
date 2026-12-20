"""Apply the M6 private inventory policy to M7 without changing the M6 checkout."""
import json
from unittest.mock import patch
from tools import m6_repo as base

MANIFESTS=base.MANIFESTS+['reports/m7.sha256']
TEXT=base.TEXT.replace('[1-6]','[1-7]')
PNG=base.PNG|{'m7-handoff'}


def inventory():
    with patch.multiple(base,MANIFESTS=MANIFESTS,TEXT=TEXT,PNG=PNG):
        return base.inventory()


if __name__=='__main__':
    print(json.dumps(inventory(),sort_keys=True))
