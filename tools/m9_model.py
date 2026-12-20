"""Oracle for M9 interactive boot picker integrated with temporary UEFI CFG table DTB handoff."""
import re
import zlib
from tools.m2_lab import require
from tools.m6_dtb import fixtures

EFI_SUCCESS = 0
EFI_INVALID_PARAMETER = (1 << 63) | 2
EFI_ABORTED = (1 << 63) | 21

SCENARIOS = [
    ('timeout_android', None),
    ('hakios_invalid_dtb', 22),
    ('hakios_abort_fallback', 1),
    ('hakios_retry_success', 2),
    ('manual_android', None),
    ('double_fault_guard', 3),
]

TAGS = [name for name, _ in SCENARIOS]
STOPS = ['prelaunch', *TAGS, 'summary']


def expected():
    samples = fixtures()
    require(
        [samples[i][0] for i in (1, 2, 3, 22)] == [
            'after_lk_32', 'after_lk_64', 'mixed_cells', 'bad_magic',
        ],
        'pinned M6 fixture indices',
    )
    return [(name, None if idx is None else samples[idx][1]) for name, idx in SCENARIOS]


def check(raw):
    clean = re.sub(r'\x1b\[[0-?]*[ -/]*[@-~]', '', raw)
    prefix, sep, body = clean.partition('M9_BEGIN')
    require(sep and not re.search(r'M\d+_', prefix), 'unexpected preamble')
    lines = (sep + body).splitlines()
    require(
        all(
            re.fullmatch(
                r'(?:M9_[A-Z_]+(?: [0-9A-F]{16}){0,2}|M8_RX [0-9A-F]{16} [0-9A-F]{16}|M8_RX_ABORT|M5_PREVIEW_[0-5])',
                line,
            )
            for line in lines
        ),
        'serial framing',
    )
    rows = iter(lines)

    def take(tag, *numbers):
        want = tag + ''.join(' %016X' % x for x in numbers)
        have = next(rows, None)
        require(have == want, ('serial', want, have))

    take('M9_BEGIN')
    init_line = next(rows, None)
    require(init_line is not None, 'missing M9_CFG_INIT')
    m = re.fullmatch(r'M9_CFG_INIT ([0-9A-F]{16})', init_line)
    require(bool(m), ('bad M9_CFG_INIT', init_line))
    init_count = int(m.group(1), 16)
    require(1 <= init_count <= 64, ('unexpected init_count', init_count))

    lab_installs = 0
    stale_retired = 0
    outcomes = {}

    for idx, (name, blob) in enumerate(expected()):
        take('M9_SCENARIO', idx)
        take('M9_ARM')
        if name == 'hakios_invalid_dtb':
            take('M9_IGNORED')
        take('M9_CLOSED')

        if name == 'timeout_android':
            take('M9_TIMEOUT')
            take('M9_ANDROID_CALL', idx)
            take('M5_PREVIEW_%d' % idx)
            take('M9_ANDROID_RC', EFI_SUCCESS)
            outcomes[name] = 'android_preview_returned'
        elif name == 'hakios_invalid_dtb':
            take('M9_H_KEY')
            take('M9_DTB_BLOCKED', 1, 0)
            outcomes[name] = 'blocked_preinstall'
        elif name == 'hakios_abort_fallback':
            take('M9_H_KEY')
            lab_installs += 1
            take('M9_LAB_INSTALLED', lab_installs, init_count + 1)
            take('M8_RX', len(blob), zlib.crc32(blob))
            take('M8_RX_ABORT')
            take('M9_HAKIOS_RC', EFI_ABORTED)
            stale_retired += 1
            take('M9_LAB_CLEANED', stale_retired, init_count)
            take('M9_FALLBACK', idx)
            take('M5_PREVIEW_%d' % idx)
            take('M9_ANDROID_RC', EFI_SUCCESS)
            outcomes[name] = 'aborted_and_fallback_ok'
        elif name == 'hakios_retry_success':
            take('M9_H_KEY')
            lab_installs += 1
            take('M9_LAB_INSTALLED', lab_installs, init_count + 1)
            take('M8_RX', len(blob), zlib.crc32(blob))
            take('M9_HAKIOS_RC', EFI_SUCCESS)
            stale_retired += 1
            take('M9_LAB_CLEANED', stale_retired, init_count)
            outcomes[name] = 'hakios_dtb_rx_ok'
        elif name == 'manual_android':
            take('M9_A_KEY')
            take('M9_ANDROID_CALL', idx)
            take('M5_PREVIEW_%d' % idx)
            take('M9_ANDROID_RC', EFI_SUCCESS)
            outcomes[name] = 'manual_android_ok'
        elif name == 'double_fault_guard':
            take('M9_H_KEY')
            lab_installs += 1
            take('M9_LAB_INSTALLED', lab_installs, init_count + 1)
            take('M8_RX', len(blob), zlib.crc32(blob))
            take('M8_RX_ABORT')
            take('M9_HAKIOS_RC', EFI_ABORTED)
            stale_retired += 1
            take('M9_LAB_CLEANED', stale_retired, init_count)
            take('M9_FALLBACK', idx)
            take('M9_ANDROID_RC', EFI_INVALID_PARAMETER)
            take('M9_DOUBLE_FAULT', idx, init_count)
            outcomes[name] = 'double_fault_recovered'
        else:
            require(False, ('unknown scenario', name))

        take('M9_CLEAN', idx, init_count)
        take('M9_HOLD')
        take('M9_BLOCKED')
        if name == 'double_fault_guard':
            take('M9_EXPLICIT')
            take('M5_PREVIEW_%d' % idx)
            take('M9_ANDROID_RC', EFI_SUCCESS)
            take('M9_RECOVERY_CLEAN', idx, init_count)
            take('M9_RECOVERED')
        take('M9_MENU_RETURN')

    take('M9_SUMMARY', stale_retired, init_count)
    take('M9_PASS')
    require(next(rows, None) is None and len(outcomes) == 6, 'extra event')
    require(lab_installs == 3 and stale_retired == 3, 'counter mismatch')
    return dict(
        init_count=init_count,
        lab_installs=lab_installs,
        stale_retired=stale_retired,
        scenarios=outcomes,
    )


def timing(delay, holds):
    require(len(delay) == 6 and len(holds) == 6, 'timer records')
    require(all(type(x) is int for x in delay + holds), 'milliseconds')
    require(1600 <= delay[0] < 4500, 'unexpected timeout expiry')
    require(all(0 <= x < 1900 for x in delay[1:]), 'key did not preempt timer')
    require(2200 <= holds[2] <= 8000 and 2200 <= holds[5] <= 8000, 'no-loop hold window')
    require(all(0 <= holds[i] <= 8000 for i in (0, 1, 3, 4)), 'hold bounds')
