#define NOMINMAX
#include "ScsiDrive.h"
#include "InterruptHandler.h"

std::vector<ScsiDrive::QPosition> ScsiDrive::ReadInitialPregapQBlock(
	DWORD first, DWORD count, PregapRead form, PregapReadStats& stats) {
	EnsureCddaReadForm(first);
	if (g_interrupt.IsInterrupted()) return {};
	return ReadPregapQBlock(first, count, form, stats);
}

// Keep the reported absolute address and its offset from the requested slot.
// The normal scan requires exact alignment. Recovery can calibrate offsets.
std::vector<ScsiDrive::QPosition> ScsiDrive::ReadPregapQBlock(
	DWORD first, DWORD count, PregapRead form, PregapReadStats& stats) {
	std::vector<QPosition> positions;
	stats.levels.clear();
	stats.damagedPositions.clear();
	stats.trace = {stats.trace.requested};
	if (!count || count > 24 || first > MAXDWORD - (count - 1)) return positions;

	const bool raw = form == PregapRead::RawPW;
	const bool audio = form != PregapRead::QOnly;
	const DWORD offset = audio ? AUDIO_SECTOR_SIZE : 0;
	const DWORD stride = offset + (raw ? SUBCHANNEL_SIZE : 16);
	const DWORD bytes = stride * count;
	std::vector<BYTE> buffer(bytes);
	BYTE cdb[12]{};
	cdb[0] = SCSI_READ_CD;
	cdb[1] = audio ? m_cddaSectorType : 0;
	cdb[2] = static_cast<BYTE>(first >> 24);
	cdb[3] = static_cast<BYTE>(first >> 16);
	cdb[4] = static_cast<BYTE>(first >> 8);
	cdb[5] = static_cast<BYTE>(first);
	cdb[8] = static_cast<BYTE>(count);
	cdb[9] = audio ? m_cddaMainChannelFlags : 0;
	cdb[10] = raw ? 1 : 2;
	DWORD actual = 0;
	if (!SendSCSIWithSense(cdb, 12, buffer.data(), bytes, nullptr, nullptr, nullptr,
		true, 3, &actual)) { ++stats.failed; stats.trace.result = "I/O failure"; return positions; }
	if (actual != bytes) { ++stats.shortReads; stats.trace.result = "short transfer"; return positions; }

	for (DWORD i = 0; i < count; ++i) {
		const BYTE* sub = buffer.data() + i * stride + offset;
		BYTE unpacked[12]{};
		if (raw) {
			int high = 0;
			for (int bit = 0; bit < 96; ++bit) {
				if (sub[bit] & 0x80) ++high;
				if (sub[bit] & 0x40) unpacked[bit / 8] |= static_cast<BYTE>(0x80 >> (bit % 8));
			}
			if (high >= 90 || high <= 6) stats.levels.push_back({first + i, high >= 90});
		}
		const BYTE* q = raw ? unpacked : sub;
		const DWORD requested = first + i;
		auto* trace = stats.trace.requested == requested ? &stats.trace : nullptr;
		const auto stored = static_cast<uint16_t>((q[10] << 8) | q[11]);
		const auto crc = SubchannelCRC16(q, 10);
		if (trace) {
			std::copy_n(q, 12, trace->bytes.begin());
			trace->stored = stored;
			trace->calculated = crc;
			trace->present = true;
		}
		if ((q[0] & 15) != 1 || q[1] == 0) {
			if (trace) trace->result = "non-position";
			++stats.nonPosition; continue;
		}
		// Some drives omit the CRC in formatted Q. Never waive it for raw P-W.
		const bool checked = raw || stored != 0;
		if (checked && stored != crc && stored != (crc ^ 0xffff)) {
			if (trace) trace->result = "CRC mismatch";
			stats.damagedPositions.push_back(requested);
			++stats.badCrc; continue;
		}
		if (trace) trace->result = "invalid BCD/time";
		auto bcd = [](BYTE v) { return v < 0xa0 && (v & 15) <= 9; };
		if (!bcd(q[1]) || !bcd(q[2]) || !bcd(q[7]) || !bcd(q[8]) || !bcd(q[9])
			|| q[8] >= 0x60 || q[9] >= 0x75) {
			stats.damagedPositions.push_back(requested);
			++stats.invalid; continue;
		}
		const int absolute = BcdToBin(q[7]) * 4500 + BcdToBin(q[8]) * 75 + BcdToBin(q[9]);
		if (absolute < 150) {
			stats.damagedPositions.push_back(requested);
			++stats.invalid; continue;
		}
		const DWORD lba = static_cast<DWORD>(absolute - 150);
		if (std::max(lba, requested) - std::min(lba, requested) > 4) {
			if (trace) trace->result = "displaced";
			++stats.stale; continue;
		}
		if (trace) trace->result = checked ? "validated" : "CRC omitted";
		int relative = -1;
		if (bcd(q[3]) && bcd(q[4]) && bcd(q[5]) && q[4] < 0x60 && q[5] < 0x75)
			relative = BcdToBin(q[3]) * 4500 + BcdToBin(q[4]) * 75 + BcdToBin(q[5]);
		positions.push_back({lba, BcdToBin(q[1]), BcdToBin(q[2]),
			static_cast<int>(requested) - static_cast<int>(lba), relative, checked, static_cast<BYTE>(q[0] >> 4)});
	}
	return positions;
}
