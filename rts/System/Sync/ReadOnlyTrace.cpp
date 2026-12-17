/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

#include "ReadOnlyTrace.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Sim/Misc/GlobalSynced.h"
#include "Sim/MoveTypes/GroundMoveType.h"
#include "Sim/MoveTypes/HoverAirMoveType.h"
#include "Sim/MoveTypes/StrafeAirMoveType.h"
#include "Sim/Objects/SolidObject.h"
#include "Sim/Path/QTPFS/Path.h"
#include "Sim/Units/Unit.h"
#include "Sim/Units/UnitHandler.h"
#include "Sim/Weapons/BombDropper.h"
#include "Sim/Weapons/Cannon.h"
#include "Sim/Weapons/Weapon.h"
#include "Sim/Weapons/WeaponDef.h"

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
	FILE* airFp = nullptr;
	FILE* wpnFp = nullptr;
	std::vector<char> rngBuf;
	std::vector<char> qtpfsBuf;
	std::vector<char> gmtBuf;
	std::vector<char> airBuf;
	std::vector<char> wpnBuf;
	WindowFilter rngWin;
	WindowFilter qtpfsWin;
	WindowFilter gmtWin;
	WindowFilter airWin;
	WindowFilter wpnWin;
	uint64_t rngSeq = 0;
	uint64_t lastGenState = 0;
	uint64_t lastEmittedSeq = 0;
	int lastEmittedFrame = std::numeric_limits<int>::min();
	bool hasEmittedRng = false;
	uint16_t nextSiteId = 0;
	std::vector<SiteSlot> siteSlots;

	static constexpr uint32_t AIR_RECORD = 128;
	static constexpr uint32_t WPN_RECORD = 128;

	struct WeaponCache {
		int lastFrame = std::numeric_limits<int>::min();
		std::vector<std::array<uint8_t, WPN_RECORD>> slots;
	};
	std::vector<WeaponCache> wpnCache;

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
		airWin.Parse(ResolveWindowEnv("RECOIL_TRACE_AIR_WINDOW", globalWin));
		wpnWin.Parse(ResolveWindowEnv("RECOIL_TRACE_WPN_WINDOW", globalWin));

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
		openBin("RECOIL_TRACE_AIR", airFp, airBuf, "RTAIR01", AIR_RECORD);
		openBin("RECOIL_TRACE_WPN", wpnFp, wpnBuf, "RTWPN01", WPN_RECORD);

		if (rngFp != nullptr)
			siteSlots.resize(SITE_CAP);
	}

	~TraceFiles()
	{
		if (rngFp != nullptr) { std::fflush(rngFp); std::fclose(rngFp); }
		if (qtpfsFp != nullptr) { std::fflush(qtpfsFp); std::fclose(qtpfsFp); }
		if (gmtFp != nullptr) { std::fflush(gmtFp); std::fclose(gmtFp); }
		if (airFp != nullptr) { std::fflush(airFp); std::fclose(airFp); }
		if (wpnFp != nullptr) { std::fflush(wpnFp); std::fclose(wpnFp); }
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

namespace {

void PutF3(uint8_t* dst, const float3& v)
{
	PutF32(dst, v.x);
	PutF32(dst + 4, v.y);
	PutF32(dst + 8, v.z);
}

} // namespace

struct Access {
static void WriteGroundMove(TraceFiles& s, int frame, const CUnit* u)
{
	const auto* gmt = dynamic_cast<const CGroundMoveType*>(u->moveType);
	if (gmt == nullptr)
		return;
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

	uint8_t rec[64];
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

static void WriteAirMove(TraceFiles& s, int frame, const CUnit* u)
{
	const auto* strafe = dynamic_cast<const CStrafeAirMoveType*>(u->moveType);
	const auto* hover = (strafe == nullptr) ? dynamic_cast<const CHoverAirMoveType*>(u->moveType) : nullptr;
	if (strafe == nullptr && hover == nullptr)
		return;
	const AAirMoveType* air = (strafe != nullptr) ? static_cast<const AAirMoveType*>(strafe) : static_cast<const AAirMoveType*>(hover);

	uint16_t flags = static_cast<uint16_t>(
		(air->collide ? 0x0001u : 0u) |
		(air->autoLand ? 0x0002u : 0u) |
		(air->dontLand ? 0x0004u : 0u) |
		(air->useSmoothMesh ? 0x0008u : 0u) |
		(air->canSubmerge ? 0x0010u : 0u) |
		(air->floatOnWater ? 0x0020u : 0u)
	);

	uint8_t rec[TraceFiles::AIR_RECORD];
	std::memset(rec, 0, sizeof(rec));
	PutI32(rec, frame);
	PutI32(rec + 4, static_cast<int32_t>(u->id));
	PutU8(rec + 8, (strafe != nullptr) ? 1u : 2u);
	PutU8(rec + 9, static_cast<uint8_t>(air->aircraftState));
	PutU8(rec + 10, static_cast<uint8_t>(air->collisionState));
	PutI32(rec + 16, (air->lastCollidee != nullptr) ? static_cast<int32_t>(air->lastCollidee->id) : -1);
	PutF3(rec + 20, air->oldGoalPos);
	PutF3(rec + 32, air->reservedLandingPos);
	PutF32(rec + 44, air->landRadiusSq);
	PutF32(rec + 48, air->orgWantedHeight);

	if (strafe != nullptr) {
		flags |= static_cast<uint16_t>(
			(strafe->loopbackAttack ? 0x0040u : 0u) |
			(strafe->isFighter ? 0x0080u : 0u)
		);
		PutI32(rec + 52, strafe->maneuverBlockTime);
		PutI32(rec + 56, strafe->maneuverState);
		PutI32(rec + 60, strafe->maneuverSubState);
		PutF32(rec + 64, strafe->lastRudderPos[0]);
		PutF32(rec + 68, strafe->lastRudderPos[1]);
		PutF32(rec + 72, strafe->lastElevatorPos[0]);
		PutF32(rec + 76, strafe->lastElevatorPos[1]);
		PutF32(rec + 80, strafe->lastAileronPos[0]);
		PutF32(rec + 84, strafe->lastAileronPos[1]);
		PutF32(rec + 88, strafe->crashAileron);
		PutF32(rec + 92, strafe->crashElevator);
		PutF32(rec + 96, strafe->crashRudder);
		PutF32(rec + 100, strafe->wingDrag);
		PutF32(rec + 104, strafe->wingAngle);
		PutF32(rec + 108, strafe->invDrag);
		PutF32(rec + 112, strafe->frontToSpeed);
		PutF32(rec + 116, strafe->speedToFront);
		PutF32(rec + 120, strafe->attackSafetyDistance);
	} else {
		flags |= static_cast<uint16_t>(
			(hover->wantToStop ? 0x0100u : 0u) |
			(hover->forceHeading ? 0x0200u : 0u) |
			(hover->airStrafe ? 0x0400u : 0u) |
			(hover->bankingAllowed ? 0x0800u : 0u)
		);
		PutI16(rec + 14, hover->wantedHeading);
		PutF3(rec + 52, hover->wantedSpeed);
		PutF3(rec + 64, hover->deltaSpeed);
		PutF3(rec + 76, hover->circlingPos);
		PutF3(rec + 88, hover->randomWind);
		PutI16(rec + 100, hover->forcedHeading);
		PutI32(rec + 104, hover->waitCounter);
		PutI32(rec + 108, hover->lastMoveRate);
		PutF32(rec + 112, hover->maxTurnAngle);
		PutF32(rec + 116, hover->turnRate);
		PutF32(rec + 120, hover->maxDrift);
		PutF32(rec + 124, hover->goalDistance);
	}
	PutU16(rec + 12, flags);
	std::fwrite(rec, 1, sizeof(rec), s.airFp);
}

static uint32_t WriteWeapons(TraceFiles& s, int frame, const CUnit* u)
{
	const std::vector<CWeapon*>& weapons = u->weapons;
	if (weapons.empty())
		return 0;
	if (u->id >= s.wpnCache.size())
		s.wpnCache.resize(static_cast<size_t>(u->id) + 1u);
	TraceFiles::WeaponCache& cache = s.wpnCache[u->id];
	const bool continuous = (cache.lastFrame == frame - 1) && (cache.slots.size() == weapons.size());
	if (!continuous)
		cache.slots.assign(weapons.size(), std::array<uint8_t, TraceFiles::WPN_RECORD>{});
	cache.lastFrame = frame;

	uint8_t rec[TraceFiles::WPN_RECORD];
	for (size_t i = 0; i < weapons.size(); ++i) {
		const CWeapon* w = weapons[i];
		if (w == nullptr)
			continue;
		const auto* cannon = dynamic_cast<const CCannon*>(w);
		const auto* bomb = (cannon == nullptr) ? dynamic_cast<const CBombDropper*>(w) : nullptr;

		uint16_t flags = static_cast<uint16_t>(
			(w->angleGood ? 0x0001u : 0u) |
			(w->avoidTarget ? 0x0002u : 0u) |
			(w->onlyForward ? 0x0004u : 0u) |
			(w->doTargetGroundPos ? 0x0008u : 0u) |
			(w->fastAutoRetargeting ? 0x0010u : 0u)
		);

		std::memset(rec, 0, sizeof(rec));
		PutU8(rec, 0x01u);
		PutU8(rec + 1, (cannon != nullptr) ? 1u : ((bomb != nullptr) ? 2u : 0u));
		PutU8(rec + 2, static_cast<uint8_t>(i));
		PutI32(rec + 4, frame);
		PutI32(rec + 8, static_cast<int32_t>(u->id));
		PutU16(rec + 14, static_cast<uint16_t>((w->weaponDef != nullptr) ? w->weaponDef->id : 0));
		PutF3(rec + 16, w->wantedDir);
		PutF3(rec + 28, w->lastRequestedDir);
		PutF3(rec + 40, w->errorVector);
		PutF3(rec + 52, w->errorVectorAdd);
		PutF3(rec + 64, w->currentTargetPos);
		PutF32(rec + 76, w->predictSpeedMod);
		PutI32(rec + 80, w->lastAimedFrame);
		PutI32(rec + 84, w->lastTargetRetry);
		PutI32(rec + 88, w->reloadStatus);
		PutI32(rec + 92, w->salvoLeft);
		if (cannon != nullptr) {
			flags |= static_cast<uint16_t>(cannon->highTrajectory ? 0x0020u : 0u);
			PutF3(rec + 96, cannon->lastTargetVec);
			PutF3(rec + 108, cannon->lastLaunchDir);
			PutF32(rec + 120, cannon->rangeBoostFactor);
			PutF32(rec + 124, cannon->gravity);
		} else if (bomb != nullptr) {
			flags |= static_cast<uint16_t>(bomb->dropTorpedoes ? 0x0080u : 0u);
			PutF32(rec + 96, bomb->tracking);
			PutF32(rec + 100, bomb->torpMoveRange);
		}
		PutU16(rec + 12, flags);

		std::array<uint8_t, TraceFiles::WPN_RECORD>& last = cache.slots[i];
		bool same = false;
		if (continuous) {
			uint8_t predicted[12];
			for (int k = 0; k < 3; ++k) {
				float e = 0.0f;
				float a = 0.0f;
				std::memcpy(&e, last.data() + 40 + 4 * k, 4);
				std::memcpy(&a, last.data() + 52 + 4 * k, 4);
				PutF32(predicted + 4 * k, e + a);
			}
			const bool errAdvanced = std::memcmp(rec + 40, predicted, 12) == 0;
			same = std::memcmp(rec + 12, last.data() + 12, 28) == 0
				&& errAdvanced
				&& std::memcmp(rec + 52, last.data() + 52, TraceFiles::WPN_RECORD - 52) == 0;
		}
		std::memcpy(last.data(), rec, TraceFiles::WPN_RECORD);
		if (same)
			continue;
		if (!continuous)
			PutU16(rec + 12, static_cast<uint16_t>(flags | 0x0040u));
		std::fwrite(rec, 1, sizeof(rec), s.wpnFp);
	}
	return static_cast<uint32_t>(weapons.size());
}

};

void OnSimFrameEnd()
{
	TraceFiles& s = State();
	if (gs == nullptr)
		return;
	const int frame = gs->frameNum;
	const bool doGmt = (s.gmtFp != nullptr) && s.gmtWin.Contains(frame);
	const bool doAir = (s.airFp != nullptr) && s.airWin.Contains(frame);
	const bool doWpn = (s.wpnFp != nullptr) && s.wpnWin.Contains(frame);
	if (!doGmt && !doAir && !doWpn)
		return;

	uint32_t slotsSeen = 0;
	for (const CUnit* u : unitHandler.GetActiveUnits()) {
		if (doGmt)
			Access::WriteGroundMove(s, frame, u);
		if (doAir)
			Access::WriteAirMove(s, frame, u);
		if (doWpn)
			slotsSeen += Access::WriteWeapons(s, frame, u);
	}

	if (doWpn) {
		uint8_t mark[9];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU32(mark + 5, slotsSeen);
		std::fwrite(mark, 1, sizeof(mark), s.wpnFp);
	}
}

} // namespace ReadOnlyTrace
