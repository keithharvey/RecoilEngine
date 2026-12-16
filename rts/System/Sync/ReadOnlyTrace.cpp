/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

#include "ReadOnlyTrace.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Sim/Misc/GlobalSynced.h"
#include "Sim/MoveTypes/GroundMoveType.h"
#include "Sim/Objects/SolidObject.h"
#include "Sim/Path/QTPFS/Path.h"
#include "Sim/Units/Unit.h"
#include "Sim/Units/UnitHandler.h"

namespace ReadOnlyTrace {
namespace {

static_assert(sizeof(float) == 4, "IEEE-754 binary32 float required");

inline void PutU8(uint8_t* dst, uint8_t v)
{
	dst[0] = v;
}

inline void PutU16(uint8_t* dst, uint16_t v)
{
	dst[0] = static_cast<uint8_t>(v & 0xFFu);
	dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void PutI16(uint8_t* dst, int16_t v)
{
	PutU16(dst, static_cast<uint16_t>(v));
}

inline void PutU32(uint8_t* dst, uint32_t v)
{
	dst[0] = static_cast<uint8_t>(v & 0xFFu);
	dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
	dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
	dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void PutI32(uint8_t* dst, int32_t v)
{
	PutU32(dst, static_cast<uint32_t>(v));
}

inline void PutU64(uint8_t* dst, uint64_t v)
{
	PutU32(dst, static_cast<uint32_t>(v & 0xFFFFFFFFull));
	PutU32(dst + 4, static_cast<uint32_t>(v >> 32));
}

inline void PutF32(uint8_t* dst, float v)
{
	uint32_t bits = 0;
	std::memcpy(&bits, &v, sizeof(bits));
	PutU32(dst, bits);
}

struct WindowFilter
{
	struct Range {
		int start;
		int end;
	};

	bool all = true;
	std::vector<Range> ranges;

	void Parse(const char* spec)
	{
		all = true;
		ranges.clear();
		if (spec == nullptr || *spec == '\0' || std::strcmp(spec, "all") == 0 || std::strcmp(spec, "*") == 0)
			return;

		const char* p = spec;
		while (*p != '\0' && ranges.size() < 64) {
			while (*p == ' ' || *p == '\t' || *p == ',')
				++p;
			if (*p == '\0')
				break;
			char* endA = nullptr;
			long a = std::strtol(p, &endA, 10);
			if (endA == p || *endA != ':') {
				while (*p != '\0' && *p != ',')
					++p;
				continue;
			}
			char* endB = nullptr;
			long b = std::strtol(endA + 1, &endB, 10);
			if (endB == endA + 1) {
				p = endA + 1;
				continue;
			}
			if (a < std::numeric_limits<int>::min()) a = std::numeric_limits<int>::min();
			if (a > std::numeric_limits<int>::max()) a = std::numeric_limits<int>::max();
			if (b < std::numeric_limits<int>::min()) b = std::numeric_limits<int>::min();
			if (b > std::numeric_limits<int>::max()) b = std::numeric_limits<int>::max();
			ranges.push_back(Range{static_cast<int>(a), static_cast<int>(b)});
			p = endB;
		}
		if (!ranges.empty())
			all = false;
	}

	inline bool Contains(int frame) const
	{
		if (all)
			return true;
		for (const Range& r : ranges) {
			if (frame >= r.start && frame <= r.end)
				return true;
		}
		return false;
	}
};

std::string NormalizeSourcePath(const char* file)
{
	if (file == nullptr || *file == '\0')
		return std::string();
	std::string out(file);
	for (char& ch : out) {
		if (ch == '\\')
			ch = '/';
	}
	const size_t pos = out.find("/rts/");
	if (pos != std::string::npos)
		out.erase(0, pos + 1);
	if (out.size() > 65535u)
		out.resize(65535u);
	return out;
}

struct TraceFiles
{
	static constexpr uint32_t SITE_CAP = 4096;
	static constexpr uint32_t SITE_MASK = SITE_CAP - 1;

	struct SiteSlot {
		const char* file = nullptr;
		const char* func = nullptr;
		uint32_t line = 0;
		uint16_t id = 0;
	};

	FILE* rngFp = nullptr;
	FILE* qtpfsFp = nullptr;
	FILE* gmtFp = nullptr;
	std::vector<char> rngBuf;
	std::vector<char> qtpfsBuf;
	std::vector<char> gmtBuf;
	WindowFilter rngWin;
	WindowFilter qtpfsWin;
	WindowFilter gmtWin;
	uint64_t rngSeq = 0;
	uint64_t lastGenState = 0;
	uint64_t lastEmittedSeq = 0;
	int lastEmittedFrame = std::numeric_limits<int>::min();
	bool hasEmittedRng = false;
	uint16_t nextSiteId = 0;
	std::vector<SiteSlot> siteSlots;

	static const char* ResolveWindowEnv(const char* specific, const char* globalSpec)
	{
		const char* s = std::getenv(specific);
		if (s != nullptr && *s != '\0')
			return s;
		return globalSpec;
	}

	static void WriteHeader(FILE* fp, const char magic[8], uint32_t version, uint32_t field3)
	{
		uint8_t hdr[16];
		std::memcpy(hdr, magic, 8);
		PutU32(hdr + 8, version);
		PutU32(hdr + 12, field3);
		std::fwrite(hdr, 1, sizeof(hdr), fp);
	}

	TraceFiles()
	{
		const char* globalWin = std::getenv("RECOIL_TRACE_WINDOW");
		rngWin.Parse(ResolveWindowEnv("RECOIL_TRACE_RNG_WINDOW", globalWin));
		qtpfsWin.Parse(ResolveWindowEnv("RECOIL_TRACE_QTPFS_WINDOW", globalWin));
		gmtWin.Parse(ResolveWindowEnv("RECOIL_TRACE_GMT_WINDOW", globalWin));

		auto openBin = [](const char* envName, FILE*& fp, std::vector<char>& buf, const char magic[8], uint32_t field3) {
			const char* path = std::getenv(envName);
			if (path == nullptr || *path == '\0')
				return;
			fp = std::fopen(path, "wb");
			if (fp != nullptr) {
				buf.resize(1u << 20);
				std::setvbuf(fp, buf.data(), _IOFBF, buf.size());
				WriteHeader(fp, magic, 1u, field3);
			}
		};

		openBin("RECOIL_TRACE_RNG", rngFp, rngBuf, "RTRNG01", 0u);
		openBin("RECOIL_TRACE_QTPFS", qtpfsFp, qtpfsBuf, "RTQTP01", 0u);
		openBin("RECOIL_TRACE_GMT", gmtFp, gmtBuf, "RTGMT01", 64u);

		if (rngFp != nullptr)
			siteSlots.resize(SITE_CAP);
	}

	~TraceFiles()
	{
		if (rngFp != nullptr) { std::fflush(rngFp); std::fclose(rngFp); }
		if (qtpfsFp != nullptr) { std::fflush(qtpfsFp); std::fclose(qtpfsFp); }
		if (gmtFp != nullptr) { std::fflush(gmtFp); std::fclose(gmtFp); }
	}

	uint16_t InternSite(const std::source_location& loc)
	{
		const char* file = loc.file_name();
		const char* func = loc.function_name();
		const uint32_t line = static_cast<uint32_t>(loc.line());
		if (file == nullptr) file = "";
		if (func == nullptr) func = "";

		const uint32_t h = (
			static_cast<uint32_t>(reinterpret_cast<uintptr_t>(file) >> 3)
			^ (line * 2654435761u)
			^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(func) >> 4)
		) & SITE_MASK;

		for (uint32_t probe = 0; probe < SITE_CAP; ++probe) {
			SiteSlot& slot = siteSlots[(h + probe) & SITE_MASK];
			if (slot.file == nullptr) {
				if (nextSiteId >= 65535u)
					return 65535u;
				const uint16_t id = nextSiteId++;
				slot.file = file;
				slot.func = func;
				slot.line = line;
				slot.id = id;

				const std::string normFile = NormalizeSourcePath(file);
				size_t funcLen = std::strlen(func);
				if (funcLen > 65535u)
					funcLen = 65535u;

				uint8_t rec[11];
				PutU8(rec, 0x02u);
				PutU16(rec + 1, id);
				PutU32(rec + 3, line);
				PutU16(rec + 7, static_cast<uint16_t>(normFile.size()));
				PutU16(rec + 9, static_cast<uint16_t>(funcLen));
				std::fwrite(rec, 1, sizeof(rec), rngFp);
				if (!normFile.empty())
					std::fwrite(normFile.data(), 1, normFile.size(), rngFp);
				if (funcLen > 0)
					std::fwrite(func, 1, funcLen, rngFp);
				return id;
			}
			if (slot.file == file && slot.line == line && slot.func == func)
				return slot.id;
		}
		return 65535u;
	}
};

TraceFiles& State()
{
	static TraceFiles s;
	return s;
}

} // namespace

void OnRngSeed(uint64_t seed, bool init, uint64_t genState, const std::source_location& loc)
{
	TraceFiles& s = State();
	if (s.rngFp == nullptr)
		return;
	const uint64_t seq = ++s.rngSeq;
	s.lastGenState = genState;
	const int frame = (gs != nullptr) ? gs->frameNum : -2;
	const uint16_t siteId = s.InternSite(loc);

	uint8_t rec[32];
	PutU8(rec, 0x03u);
	PutI32(rec + 1, frame);
	PutU8(rec + 5, init ? 1u : 0u);
	PutU64(rec + 6, seq);
	PutU64(rec + 14, seed);
	PutU64(rec + 22, genState);
	PutU16(rec + 30, siteId);
	std::fwrite(rec, 1, sizeof(rec), s.rngFp);

	s.lastEmittedSeq = seq;
	s.lastEmittedFrame = frame;
	s.hasEmittedRng = true;
}

void OnRngDraw(uint32_t bound, uint32_t result, uint64_t genState, const std::source_location& loc)
{
	TraceFiles& s = State();
	if (s.rngFp == nullptr)
		return;
	const uint64_t seq = ++s.rngSeq;
	const uint64_t prevGenState = s.lastGenState;
	s.lastGenState = genState;
	const int frame = (gs != nullptr) ? gs->frameNum : -2;
	if (!s.rngWin.Contains(frame))
		return;

	const uint16_t siteId = s.InternSite(loc);

	if (!s.hasEmittedRng || frame != s.lastEmittedFrame || seq != s.lastEmittedSeq + 1) {
		uint8_t mark[21];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU64(mark + 5, seq - 1);
		PutU64(mark + 13, prevGenState);
		std::fwrite(mark, 1, sizeof(mark), s.rngFp);
	}

	uint8_t rec[15];
	PutU8(rec, 0x01u);
	PutI32(rec + 1, frame);
	PutU32(rec + 5, bound);
	PutU32(rec + 9, result);
	PutU16(rec + 13, siteId);
	std::fwrite(rec, 1, sizeof(rec), s.rngFp);

	s.lastEmittedSeq = seq;
	s.lastEmittedFrame = frame;
	s.hasEmittedRng = true;
}

void OnQtpfsPath(const QTPFS::IPath* path, bool found, QtpfsKind kind)
{
	TraceFiles& s = State();
	if (s.qtpfsFp == nullptr || path == nullptr)
		return;
	const int frame = (gs != nullptr) ? gs->frameNum : -2;
	if (!s.qtpfsWin.Contains(frame))
		return;

	const CSolidObject* owner = path->GetOwner();
	const int32_t unitId = (owner != nullptr) ? static_cast<int32_t>(owner->id) : -1;
	const uint32_t nPts = static_cast<uint32_t>(path->NumPoints());
	const float3& goal = path->GetGoalPosition();
	const uint8_t flags =
		(found ? 0x01u : 0u) |
		(path->IsRawPath() ? 0x02u : 0u) |
		(path->IsFullPath() ? 0x04u : 0u) |
		(path->IsPartialPath() ? 0x08u : 0u);

	uint8_t hdr[40];
	PutI32(hdr, frame);
	PutU8(hdr + 4, static_cast<uint8_t>(kind));
	PutU8(hdr + 5, flags);
	PutU16(hdr + 6, 0u);
	PutI32(hdr + 8, unitId);
	PutU32(hdr + 12, static_cast<uint32_t>(path->GetID()));
	PutI32(hdr + 16, static_cast<int32_t>(path->GetPathType()));
	PutU32(hdr + 20, static_cast<uint32_t>(path->GetNumPathUpdates()));
	PutF32(hdr + 24, path->GetRadius());
	PutF32(hdr + 28, goal.x);
	PutF32(hdr + 32, goal.z);
	PutU32(hdr + 36, nPts);
	std::fwrite(hdr, 1, sizeof(hdr), s.qtpfsFp);

	uint8_t ptBuf[8];
	for (uint32_t i = 0; i < nPts; ++i) {
		const float3& pt = path->GetPoint(i);
		PutF32(ptBuf, pt.x);
		PutF32(ptBuf + 4, pt.z);
		std::fwrite(ptBuf, 1, sizeof(ptBuf), s.qtpfsFp);
	}
}

void OnQtpfsRequest(const CSolidObject* owner, unsigned int pathId, int pathType, float radius, float srcX, float srcZ, float goalX, float goalZ)
{
	TraceFiles& s = State();
	if (s.qtpfsFp == nullptr)
		return;
	const int frame = (gs != nullptr) ? gs->frameNum : -2;
	if (!s.qtpfsWin.Contains(frame))
		return;

	const int32_t unitId = (owner != nullptr) ? static_cast<int32_t>(owner->id) : -1;

	uint8_t rec[48];
	PutI32(rec, frame);
	PutU8(rec + 4, static_cast<uint8_t>(QTPFS_REQUEST));
	PutU8(rec + 5, 0u);
	PutU16(rec + 6, 0u);
	PutI32(rec + 8, unitId);
	PutU32(rec + 12, static_cast<uint32_t>(pathId));
	PutI32(rec + 16, static_cast<int32_t>(pathType));
	PutU32(rec + 20, 0u);
	PutF32(rec + 24, radius);
	PutF32(rec + 28, goalX);
	PutF32(rec + 32, goalZ);
	PutU32(rec + 36, 1u);
	PutF32(rec + 40, srcX);
	PutF32(rec + 44, srcZ);
	std::fwrite(rec, 1, sizeof(rec), s.qtpfsFp);
}

void OnSimFrameEnd()
{
	TraceFiles& s = State();
	if (s.gmtFp == nullptr || gs == nullptr)
		return;
	const int frame = gs->frameNum;
	if (!s.gmtWin.Contains(frame))
		return;

	const std::vector<CUnit*>& activeUnits = unitHandler.GetActiveUnits();
	uint8_t rec[64];
	for (const CUnit* u : activeUnits) {
		const auto* gmt = dynamic_cast<const CGroundMoveType*>(u->moveType);
		if (gmt == nullptr)
			continue;
		const uint16_t flags = static_cast<uint16_t>(
			(gmt->atGoal ? 0x0001u : 0u) |
			(gmt->atEndOfPath ? 0x0002u : 0u) |
			(gmt->wantRepath ? 0x0004u : 0u) |
			(gmt->reversing ? 0x0008u : 0u) |
			(gmt->idling ? 0x0010u : 0u) |
			(gmt->useRawMovement ? 0x0020u : 0u) |
			(gmt->pathingFailed ? 0x0040u : 0u) |
			(gmt->pathingArrived ? 0x0080u : 0u) |
			(gmt->positionStuck ? 0x0100u : 0u) |
			(gmt->avoidingUnits ? 0x0200u : 0u)
		);
		const float3& cwp = gmt->currWayPoint;
		const float3& nwp = gmt->nextWayPoint;

		PutI32(rec, frame);
		PutI32(rec + 4, static_cast<int32_t>(u->id));
		PutU32(rec + 8, static_cast<uint32_t>(gmt->pathID));
		PutU32(rec + 12, static_cast<uint32_t>(gmt->nextPathId));
		PutF32(rec + 16, gmt->turnSpeed);
		PutF32(rec + 20, gmt->deltaSpeed);
		PutF32(rec + 24, gmt->terrainSpeedMod);
		PutF32(rec + 28, gmt->wantedSpeed);
		PutF32(rec + 32, gmt->currentSpeed);
		PutI16(rec + 36, static_cast<int16_t>(gmt->wantedHeading));
		PutU16(rec + 38, flags);
		PutU32(rec + 40, static_cast<uint32_t>(gmt->numIdlingUpdates));
		PutU32(rec + 44, static_cast<uint32_t>(gmt->numIdlingSlowUpdates));
		PutF32(rec + 48, cwp.x);
		PutF32(rec + 52, cwp.z);
		PutF32(rec + 56, nwp.x);
		PutF32(rec + 60, nwp.z);
		std::fwrite(rec, 1, sizeof(rec), s.gmtFp);
	}
}

} // namespace ReadOnlyTrace
