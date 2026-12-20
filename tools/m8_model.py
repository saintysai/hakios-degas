"""Oracle for M8 UEFI configuration table DTB handoff and recovery scenarios."""
import re
import zlib
from tools.m2_lab import require
from tools.m6_dtb import fixtures

SCENARIOS = [
    ('valid_install_and_cleanup', 1, 0, 'rx'),
    ('invalid_dtb_never_installed', 22, 1, 'none'),
    ('invalid_node_never_installed', 6, 2, 'none'),
    ('invalid_prop_never_installed', 12, 3, 'none'),
    ('receiver_missing_table', None, 10, 'miss'),
    ('receiver_abort_recovers', 2, 11, 'abort'),
    ('corrupted_receiver_image_recovers', 3, 12, 'none'),
    ('retry_after_failure_clean', 4, 0, 'rx'),
    ('replace_in_place_no_duplicate', 5, 0, 'replace'),
    ('post_uninstall_receiver_sees_absent', None, 10, 'miss'),
    ('double_uninstall_returns_not_found', None, 13, 'none'),
    ('final_clean_handoff', 1, 0, 'rx'),
]


def expected():
    samples = fixtures()
    require(
        [samples[i][0] for i in (1, 2, 3, 4, 5, 6, 12, 22)] == [
            'after_lk_32', 'after_lk_64', 'mixed_cells', 'inner_bound',
            'unrelated', 'missing_chosen', 'fb_shifted', 'bad_magic',
        ],
        'pinned M6 fixture indices',
    )
    out = []
    for name, sample_idx, outcome, kind in SCENARIOS:
        blob = None if sample_idx is None else samples[sample_idx][1]
        out.append((name, blob, outcome, kind))
    return out


def check(raw):
    clean = re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]', '', raw)
    prefix, sep, body = clean.partition('M8_BEGIN')
    require(sep and not re.search(r'M\d+_', prefix), 'unexpected preamble')
    lines = (sep + body).splitlines()
    require(
        all(re.fullmatch(r'M8_[A-Z_]+(?: [0-9A-F]{16}){0,2}', line) for line in lines),
        'serial framing',
    )
    rows = iter(lines)

    def take(tag, *numbers):
        want = tag + ''.join(' %016X' % x for x in numbers)
        have = next(rows, None)
        require(have == want, ('serial', want, have))

    take('M8_BEGIN')
    init_line = next(rows, None)
    require(init_line is not None, 'missing M8_CFG_INIT')
    m = re.fullmatch(r'M8_CFG_INIT ([0-9A-F]{16})', init_line)
    require(bool(m), ('bad M8_CFG_INIT', init_line))
    init_count = int(m.group(1), 16)
    require(1 <= init_count <= 64, ('unexpected init_count', init_count))

    observed = {}
    for i, (name, blob, outcome, kind) in enumerate(expected()):
        take('M8_CASE', i)
        if kind == 'replace':
            take('M8_REPLACED')
            take('M8_RX', len(blob), zlib.crc32(blob))
        elif kind == 'rx':
            take('M8_RX', len(blob), zlib.crc32(blob))
        elif kind == 'abort':
            take('M8_RX', len(blob), zlib.crc32(blob))
            take('M8_RX_ABORT')
        elif kind == 'miss':
            take('M8_RX_MISS')
        take('M8_RESULT', outcome, init_count)
        observed[name] = outcome
        if i == 5:
            take('M8_MIDPOINT')

    take('M8_STALE_CLEAN', 7, init_count)
    take('M8_COMPLETE')
    require(next(rows, None) is None and len(observed) == 12, 'extra event')
    return dict(init_count=init_count, stale_retired=7, cases=observed)
