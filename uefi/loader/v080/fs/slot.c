/* Part of the loader (included by loader.c, or by tests/fs on a computer): which slot the phone runs, _a or _b. */
/*
 * An A/B phone has two of each partition that an update replaces (boot_a, boot_b, vendor_a in super and vendor_b),
 * and runs one set while an update writes the other. After an update it runs the other one: reading vendor_a then
 * gives the firmware the phone had before, or nothing. Who keeps track differs:
 *
 *   the command line   androidboot.slot_suffix=_b (or androidboot.slot=b): what the bootloader told Android, if the
 *                      loader was started with it (ABL gives it to a kernel; our UEFI may have it from its start)
 *   misc               the AOSP boot control block ("BCAB", at 2048): Pixel, MediaTek, most phones that are not
 *                      Qualcomm's; each slot's priority, its tries left, whether it booted
 *   the GPT            Qualcomm's ABL keeps it in boot_a's and boot_b's attributes: active, priority, successful,
 *                      unbootable, in the high bits a vendor may use
 *
 * Each answers "_a", "_b", or 0 when it does not know; slot_pick takes the first that knows, in that order. A phone
 * without slots (no boot_a) has "": its partitions are named without one.
 */

/* androidboot.slot_suffix=_x or androidboot.slot=x in a command line */
FS_API const char *
slot_from_cmdline(const char *line)
{
	static const char *const keys[] = { "androidboot.slot_suffix=_", "androidboot.slot=" };

	for (const char *p = line; p && *p; p++) {
		if (p != line && p[-1] != ' ')
			continue;
		for (unsigned k = 0; k < 2; k++) {
			const char *key = keys[k], *q = p;
			while (*key && *q == *key) {
				key++;
				q++;
			}
			if (*key == 0 && (*q == 'a' || *q == 'b') && (q[1] == 0 || q[1] == ' '))
				return *q == 'a' ? "_a" : "_b";
		}
	}
	return 0;
}

/* misc's boot control block (AOSP's bootloader_control, in bootloader_message_ab's slot_suffix field) */
FS_API const char *
slot_from_misc(const struct vol *misc)
{
	uint8_t b[32];

	if (!misc || misc->size < 2048 + 32 || !misc->read(misc->ctx, 2048, sizeof(b), b))
		return 0;
	if (fs_le32(b + 4) != 0x42414342u)      /* "BCAB" */
		return 0;
	unsigned slots = b[9] & 7;
	int best = -1, best_priority = 0;
	for (unsigned s = 0; s < slots && s < 2; s++) {
		unsigned info = b[12 + 2 * s];
		unsigned priority = info & 15, tries = info >> 4 & 7, successful = info >> 7 & 1;
		/* a slot may boot when it has a priority and either booted once or still has tries */
		if (priority && (successful || tries) && (int)priority > best_priority) {
			best = (int)s;
			best_priority = (int)priority;
		}
	}
	if (best < 0) {         /* nothing bootable: what the block names, if it names one */
		if (b[0] == '_' && (b[1] == 'a' || b[1] == 'b'))
			return b[1] == 'a' ? "_a" : "_b";
		return 0;
	}
	return best == 0 ? "_a" : "_b";
}

/* Qualcomm's GPT attributes of boot_a and boot_b (the 64 bits of each entry, at byte 48 of it) */
FS_API const char *
slot_from_gpt(uint64_t a, uint64_t b)
{
	const uint64_t active = 1ull << 50, unbootable = 1ull << 55;
	unsigned pa = (unsigned)(a >> 48 & 3), pb = (unsigned)(b >> 48 & 3);

	if (!a && !b)
		return 0;
	/* the active bit first; then the higher priority of the slots that are not marked unbootable */
	if ((a & active) && !(b & active))
		return "_a";
	if ((b & active) && !(a & active))
		return "_b";
	if (a & unbootable)
		pa = 0;
	if (b & unbootable)
		pb = 0;
	if (pa == pb)
		return 0;
	return pa > pb ? "_a" : "_b";
}

/* The first that knows: the command line, misc, the GPT; "" on a phone without slots, "_a" when nothing knows */
FS_API const char *
slot_pick(int has_slots, const char *cmdline, const struct vol *misc, uint64_t gpt_a, uint64_t gpt_b)
{
	const char *s;

	if (!has_slots)
		return "";
	if ((s = slot_from_cmdline(cmdline)) || (s = slot_from_misc(misc)) || (s = slot_from_gpt(gpt_a, gpt_b)))
		return s;
	return "_a";
}
