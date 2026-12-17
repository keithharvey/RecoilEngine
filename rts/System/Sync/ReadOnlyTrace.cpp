/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

#include "ReadOnlyTrace.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <variant>
#include <vector>

#include "Lua/LuaRulesParams.h"
#include "Map/Ground.h"
#include "Map/MapInfo.h"
#include "Map/MetalMap.h"
#include "Map/ReadMap.h"
#include "Sim/Features/Feature.h"
#include "Sim/Misc/GlobalSynced.h"
#include "Sim/Misc/LosHandler.h"
#include "Sim/Misc/TeamHandler.h"
#include "Sim/MoveTypes/GroundMoveType.h"
#include "Sim/MoveTypes/HoverAirMoveType.h"
#include "Sim/MoveTypes/ScriptMoveType.h"
#include "Sim/MoveTypes/StaticMoveType.h"
#include "Sim/MoveTypes/StrafeAirMoveType.h"
#include "Sim/Objects/SolidObject.h"
#include "Sim/Path/IPathManager.h"
#include "Sim/Path/QTPFS/Path.h"
#include "Sim/Projectiles/WeaponProjectiles/WeaponProjectile.h"
#include "Sim/Projectiles/WeaponProjectiles/WeaponProjectileTypes.h"
#include "Sim/Units/CommandAI/Command.h"
#include "Sim/Units/CommandAI/CommandAI.h"
#include "Sim/Units/CommandAI/FactoryCAI.h"
#include "Sim/Units/CommandAI/MobileCAI.h"
#include "Sim/Units/Unit.h"
#include "Sim/Units/UnitDef.h"
#include "Sim/Units/UnitHandler.h"
#include "Sim/Units/UnitTypes/Builder.h"
#include "Sim/Units/UnitTypes/Factory.h"
#include "Sim/Weapons/BombDropper.h"
#include "Sim/Weapons/Cannon.h"
#include "Sim/Weapons/PlasmaRepulser.h"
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

inline void PutF3(uint8_t* dst, const float3& v)
{
	PutF32(dst, v.x);
	PutF32(dst + 4, v.y);
	PutF32(dst + 8, v.z);
}

inline void PushU8(std::vector<uint8_t>& out, uint8_t v)
{
	out.push_back(v);
}

inline void PushU16(std::vector<uint8_t>& out, uint16_t v)
{
	const size_t n = out.size();
	out.resize(n + 2);
	PutU16(out.data() + n, v);
}

inline void PushI16(std::vector<uint8_t>& out, int16_t v)
{
	PushU16(out, static_cast<uint16_t>(v));
}

inline void PushU32(std::vector<uint8_t>& out, uint32_t v)
{
	const size_t n = out.size();
	out.resize(n + 4);
	PutU32(out.data() + n, v);
}

inline void PushI32(std::vector<uint8_t>& out, int32_t v)
{
	PushU32(out, static_cast<uint32_t>(v));
}

inline void PushF32(std::vector<uint8_t>& out, float v)
{
	const size_t n = out.size();
	out.resize(n + 4);
	PutF32(out.data() + n, v);
}

inline void PushF3(std::vector<uint8_t>& out, const float3& v)
{
	const size_t n = out.size();
	out.resize(n + 12);
	PutF3(out.data() + n, v);
}

inline bool SafeRuleKey(const std::string& key)
{
	if (key.empty() || key.size() > 65535u)
		return false;
	std::string lower;
	lower.reserve(key.size());
	for (unsigned char c : key) {
		if (!(std::isalnum(c) || c == '_'))
			return false;
		lower.push_back(static_cast<char>(std::tolower(c)));
	}
	if (lower.find("player") != std::string::npos) return false;
	if (lower.find("account") != std::string::npos) return false;
	if (lower.find("userid") != std::string::npos) return false;
	if (lower.find("name") != std::string::npos) return false;
	return true;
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

	struct HeightRect {
		int x1;
		int z1;
		int x2;
		int z2;
	};

	FILE* rngFp = nullptr;
	FILE* qtpfsFp = nullptr;
	FILE* gmtFp = nullptr;
	FILE* airFp = nullptr;
	FILE* wpnFp = nullptr;
	FILE* uniFp = nullptr;
	FILE* hmpFp = nullptr;
	std::vector<char> rngBuf;
	std::vector<char> qtpfsBuf;
	std::vector<char> gmtBuf;
	std::vector<char> airBuf;
	std::vector<char> wpnBuf;
	std::vector<char> uniBuf;
	std::vector<char> hmpBuf;
	WindowFilter rngWin;
	WindowFilter qtpfsWin;
	WindowFilter gmtWin;
	WindowFilter airWin;
	WindowFilter wpnWin;
	WindowFilter uniWin;
	WindowFilter hmpWin;
	uint64_t rngSeq = 0;
	uint64_t lastGenState = 0;
	uint64_t lastEmittedSeq = 0;
	int lastEmittedFrame = std::numeric_limits<int>::min();
	bool hasEmittedRng = false;
	uint16_t nextSiteId = 0;
	std::vector<SiteSlot> siteSlots;

	static constexpr uint32_t AIR_RECORD = 128;
	static constexpr uint32_t WPN_RECORD = 128;
	static constexpr uint32_t UNI_POSE_BYTES = 88;
	static constexpr uint32_t UNI_META_BYTES = 52;
	static constexpr uint32_t UNI_RES_BYTES = 16;

	struct WeaponCache {
		int lastFrame = std::numeric_limits<int>::min();
		std::vector<std::array<uint8_t, WPN_RECORD>> slots;
	};
	std::vector<WeaponCache> wpnCache;
	std::vector<uint32_t> wpnPrevActive;
	std::vector<uint32_t> wpnCurrActive;

	struct UnitCache {
		int lastFrame = std::numeric_limits<int>::min();
		std::array<uint8_t, UNI_POSE_BYTES> pose{};
		std::array<uint8_t, UNI_META_BYTES> meta{};
		std::array<uint8_t, UNI_RES_BYTES> res{};
		std::vector<uint8_t> sensors;
		std::vector<uint8_t> stances;
		std::vector<uint8_t> queues;
		std::vector<uint8_t> arm;
		std::vector<uint8_t> wstate;
		std::vector<uint8_t> extra;
		std::vector<uint8_t> posErr;
		std::vector<uint8_t> path;
	};
	std::vector<UnitCache> uniCache;
	std::vector<uint32_t> uniPrevActive;
	std::vector<uint32_t> uniCurrActive;
	std::vector<uint8_t> radarErrCache;
	std::vector<uint8_t> scratch;
	std::vector<float3> pathPts;
	std::vector<int> pathStarts;
	std::vector<const LuaRulesParams::Params::value_type*> ruleEntries;

	std::vector<HeightRect> dirtyHeightRects;
	bool hmpInitialWritten = false;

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
		uniWin.Parse(ResolveWindowEnv("RECOIL_TRACE_UNI_WINDOW", globalWin));
		hmpWin.Parse(ResolveWindowEnv("RECOIL_TRACE_HMP_WINDOW", globalWin));

		auto openBin = [](const char* envName, FILE*& fp, std::vector<char>& buf, const char magic[8], uint32_t version, uint32_t field3) {
			const char* path = std::getenv(envName);
			if (path == nullptr || *path == '\0')
				return;
			fp = std::fopen(path, "wb");
			if (fp != nullptr) {
				buf.resize(1u << 20);
				std::setvbuf(fp, buf.data(), _IOFBF, buf.size());
				WriteHeader(fp, magic, version, field3);
			}
		};

		openBin("RECOIL_TRACE_RNG", rngFp, rngBuf, "RTRNG01", 1u, 0u);
		openBin("RECOIL_TRACE_QTPFS", qtpfsFp, qtpfsBuf, "RTQTP01", 1u, 0u);
		openBin("RECOIL_TRACE_GMT", gmtFp, gmtBuf, "RTGMT01", 1u, 64u);
		openBin("RECOIL_TRACE_AIR", airFp, airBuf, "RTAIR01", 2u, AIR_RECORD);
		openBin("RECOIL_TRACE_WPN", wpnFp, wpnBuf, "RTWPN01", 2u, WPN_RECORD);
		openBin("RECOIL_TRACE_UNI", uniFp, uniBuf, "RTUNI01", 1u, 0u);
		openBin("RECOIL_TRACE_HMP", hmpFp, hmpBuf, "RTHMP01", 1u, 0u);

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
		if (uniFp != nullptr) { std::fflush(uniFp); std::fclose(uniFp); }
		if (hmpFp != nullptr) { std::fflush(hmpFp); std::fclose(hmpFp); }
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

inline void WriteUniTagged(FILE* fp, uint8_t tag, int frame, int32_t unitId, const uint8_t* payload, size_t len)
{
	uint8_t hdr[9];
	PutU8(hdr, tag);
	PutI32(hdr + 1, frame);
	PutI32(hdr + 5, unitId);
	std::fwrite(hdr, 1, sizeof(hdr), fp);
	if (len > 0)
		std::fwrite(payload, 1, len, fp);
}

inline void EncodeCommandQueue(std::vector<uint8_t>& out, const CCommandQueue& q)
{
	PushU32(out, static_cast<uint32_t>(q.size()));
	for (const Command& c : q) {
		PushI32(out, static_cast<int32_t>(c.GetID()));
		PushU8(out, static_cast<uint8_t>(c.GetOpts()));
		PushU32(out, static_cast<uint32_t>(c.GetTag()));
		const uint32_t np = static_cast<uint32_t>(c.GetNumParams());
		PushU32(out, np);
		for (uint32_t k = 0; k < np; ++k)
			PushF32(out, c.GetParam(k));
	}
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

void OnHeightMapSynced(int x1, int z1, int x2, int z2)
{
	TraceFiles& s = State();
	if (s.hmpFp == nullptr || gs == nullptr || gs->frameNum < 0)
		return;
	s.dirtyHeightRects.push_back(TraceFiles::HeightRect{x1, z1, x2, z2});
}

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

static uint32_t WriteAirMove(TraceFiles& s, int frame, const CUnit* u)
{
	const auto* strafe = dynamic_cast<const CStrafeAirMoveType*>(u->moveType);
	const auto* hover = (strafe == nullptr) ? dynamic_cast<const CHoverAirMoveType*>(u->moveType) : nullptr;
	if (strafe == nullptr && hover == nullptr)
		return 0;
	const AAirMoveType* air = (strafe != nullptr) ? static_cast<const AAirMoveType*>(strafe) : static_cast<const AAirMoveType*>(hover);

	uint16_t flags = static_cast<uint16_t>(
		(air->collide ? 0x0001u : 0u) |
		(air->autoLand ? 0x0002u : 0u) |
		(air->dontLand ? 0x0004u : 0u) |
		(air->useSmoothMesh ? 0x0008u : 0u) |
		(air->canSubmerge ? 0x0010u : 0u) |
		(air->floatOnWater ? 0x0020u : 0u)
	);

	uint8_t rec[1 + TraceFiles::AIR_RECORD];
	std::memset(rec, 0, sizeof(rec));
	rec[0] = 0x01u;
	uint8_t* body = rec + 1;
	PutI32(body, frame);
	PutI32(body + 4, static_cast<int32_t>(u->id));
	PutU8(body + 8, (strafe != nullptr) ? 1u : 2u);
	PutU8(body + 9, static_cast<uint8_t>(air->aircraftState));
	PutU8(body + 10, static_cast<uint8_t>(air->collisionState));
	PutI32(body + 16, (air->lastCollidee != nullptr) ? static_cast<int32_t>(air->lastCollidee->id) : -1);
	PutF3(body + 20, air->oldGoalPos);
	PutF3(body + 32, air->reservedLandingPos);
	PutF32(body + 44, air->landRadiusSq);
	PutF32(body + 48, air->orgWantedHeight);

	if (strafe != nullptr) {
		flags |= static_cast<uint16_t>(
			(strafe->loopbackAttack ? 0x0040u : 0u) |
			(strafe->isFighter ? 0x0080u : 0u)
		);
		PutI32(body + 52, strafe->maneuverBlockTime);
		PutI32(body + 56, strafe->maneuverState);
		PutI32(body + 60, strafe->maneuverSubState);
		PutF32(body + 64, strafe->lastRudderPos[0]);
		PutF32(body + 68, strafe->lastRudderPos[1]);
		PutF32(body + 72, strafe->lastElevatorPos[0]);
		PutF32(body + 76, strafe->lastElevatorPos[1]);
		PutF32(body + 80, strafe->lastAileronPos[0]);
		PutF32(body + 84, strafe->lastAileronPos[1]);
		PutF32(body + 88, strafe->crashAileron);
		PutF32(body + 92, strafe->crashElevator);
		PutF32(body + 96, strafe->crashRudder);
		PutF32(body + 100, strafe->wingDrag);
		PutF32(body + 104, strafe->wingAngle);
		PutF32(body + 108, strafe->invDrag);
		PutF32(body + 112, strafe->frontToSpeed);
		PutF32(body + 116, strafe->speedToFront);
		PutF32(body + 120, strafe->attackSafetyDistance);
	} else {
		flags |= static_cast<uint16_t>(
			(hover->wantToStop ? 0x0100u : 0u) |
			(hover->forceHeading ? 0x0200u : 0u) |
			(hover->airStrafe ? 0x0400u : 0u) |
			(hover->bankingAllowed ? 0x0800u : 0u)
		);
		PutI16(body + 14, hover->wantedHeading);
		PutF3(body + 52, hover->wantedSpeed);
		PutF3(body + 64, hover->deltaSpeed);
		PutF3(body + 76, hover->circlingPos);
		PutF3(body + 88, hover->randomWind);
		PutI16(body + 100, hover->forcedHeading);
		PutI32(body + 104, hover->waitCounter);
		PutI32(body + 108, hover->lastMoveRate);
		PutF32(body + 112, hover->maxTurnAngle);
		PutF32(body + 116, hover->turnRate);
		PutF32(body + 120, hover->maxDrift);
		PutF32(body + 124, hover->goalDistance);
	}
	PutU16(body + 12, flags);
	std::fwrite(rec, 1, sizeof(rec), s.airFp);
	return 1;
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
	s.wpnCurrActive.push_back(static_cast<uint32_t>(u->id));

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

static void WriteRadarErrIfChanged(TraceFiles& s, int frame, int numAllies)
{
	if (losHandler == nullptr)
		return;
	std::vector<uint8_t>& buf = s.scratch;
	buf.clear();
	PushF32(buf, losHandler->GetBaseRadarErrorSize());
	PushU8(buf, static_cast<uint8_t>(numAllies));
	for (int a = 0; a < numAllies; ++a)
		PushF32(buf, losHandler->GetAllyTeamRadarErrorSize(a));
	if (buf != s.radarErrCache) {
		s.radarErrCache = buf;
		uint8_t hdr[5];
		PutU8(hdr, 0x0Eu);
		PutI32(hdr + 1, frame);
		std::fwrite(hdr, 1, sizeof(hdr), s.uniFp);
		std::fwrite(buf.data(), 1, buf.size(), s.uniFp);
	}
}

static void WriteUnitState(TraceFiles& s, int frame, int numAllies, const CUnit* u)
{
	const int32_t uid = static_cast<int32_t>(u->id);
	if (static_cast<size_t>(uid) >= s.uniCache.size())
		s.uniCache.resize(static_cast<size_t>(uid) + 1u);
	TraceFiles::UnitCache& cache = s.uniCache[uid];
	const bool continuous = (cache.lastFrame == frame - 1);
	cache.lastFrame = frame;
	s.uniCurrActive.push_back(static_cast<uint32_t>(uid));

	// 0x01 UNI_POSE: 22 binary32 floats matching widget U
	uint8_t pose[TraceFiles::UNI_POSE_BYTES];
	PutF3(pose + 0, u->pos);
	PutF32(pose + 12, u->speed.x);
	PutF32(pose + 16, u->speed.y);
	PutF32(pose + 20, u->speed.z);
	PutF32(pose + 24, u->speed.w);
	PutF32(pose + 28, u->health);
	PutF32(pose + 32, u->maxHealth);
	PutF32(pose + 36, u->paralyzeDamage);
	PutF32(pose + 40, u->captureProgress);
	PutF32(pose + 44, u->buildProgress);
	PutF32(pose + 48, static_cast<float>(u->heading));
	PutF3(pose + 52, u->frontdir);
	PutF3(pose + 64, u->rightdir);
	PutF3(pose + 76, u->updir);
	if (!continuous || std::memcmp(pose, cache.pose.data(), sizeof(pose)) != 0) {
		std::memcpy(cache.pose.data(), pose, sizeof(pose));
		WriteUniTagged(s.uniFp, 0x01u, frame, uid, pose, sizeof(pose));
	}

	// 0x03 UNI_META: def_id, team, allyteam, blocking, move_type, move_state, aircraft_state, goal, cwp, nwp
	const AMoveType* amt = u->moveType;
	const auto* gmt = dynamic_cast<const CGroundMoveType*>(amt);
	const auto* hover = (gmt == nullptr) ? dynamic_cast<const CHoverAirMoveType*>(amt) : nullptr;
	const auto* strafe = (gmt == nullptr && hover == nullptr) ? dynamic_cast<const CStrafeAirMoveType*>(amt) : nullptr;
	const auto* staticmt = (gmt == nullptr && hover == nullptr && strafe == nullptr) ? dynamic_cast<const CStaticMoveType*>(amt) : nullptr;
	const auto* scriptmt = (gmt == nullptr && hover == nullptr && strafe == nullptr && staticmt == nullptr) ? dynamic_cast<const CScriptMoveType*>(amt) : nullptr;
	uint8_t moveTypeCode = 0u;
	uint8_t aircraftState = 0xFFu;
	if (gmt != nullptr) moveTypeCode = 1u;
	else if (hover != nullptr) { moveTypeCode = 2u; aircraftState = static_cast<uint8_t>(hover->aircraftState); }
	else if (strafe != nullptr) { moveTypeCode = 3u; aircraftState = static_cast<uint8_t>(strafe->aircraftState); }
	else if (staticmt != nullptr) moveTypeCode = 4u;
	else if (scriptmt != nullptr) moveTypeCode = 5u;

	uint8_t moveStateCode = 0u;
	if (amt != nullptr) {
		switch (amt->progressState) {
			case AMoveType::Done: moveStateCode = 0u; break;
			case AMoveType::Active: moveStateCode = 1u; break;
			case AMoveType::Failed: moveStateCode = 2u; break;
			default: moveStateCode = 0u; break;
		}
	}

	uint8_t meta[TraceFiles::UNI_META_BYTES];
	std::memset(meta, 0, sizeof(meta));
	PutI32(meta + 0, (u->unitDef != nullptr) ? static_cast<int32_t>(u->unitDef->id) : 0);
	PutI32(meta + 4, static_cast<int32_t>(u->team));
	PutI32(meta + 8, static_cast<int32_t>(u->allyteam));
	PutU8(meta + 12, u->HasPhysicalStateBit(CSolidObject::PSTATE_BIT_BLOCKING) ? 1u : 0u);
	PutU8(meta + 13, moveTypeCode);
	PutU8(meta + 14, moveStateCode);
	PutU8(meta + 15, aircraftState);
	if (amt != nullptr)
		PutF3(meta + 16, amt->goalPos);
	if (gmt != nullptr) {
		PutF3(meta + 28, gmt->GetCurrWayPoint());
		PutF3(meta + 40, gmt->GetNextWayPoint());
	}
	if (!continuous || std::memcmp(meta, cache.meta.data(), sizeof(meta)) != 0) {
		std::memcpy(cache.meta.data(), meta, sizeof(meta));
		WriteUniTagged(s.uniFp, 0x03u, frame, uid, meta, sizeof(meta));
	}

	// 0x05 UNI_SENSORS_LOS
	std::vector<uint8_t>& buf = s.scratch;
	buf.clear();
	PushF32(buf, static_cast<float>(u->losRadius));
	PushF32(buf, static_cast<float>(u->airLosRadius));
	PushF32(buf, static_cast<float>(u->radarRadius));
	PushF32(buf, static_cast<float>(u->sonarRadius));
	PushF32(buf, static_cast<float>(u->seismicRadius));
	PushF32(buf, static_cast<float>(u->jammerRadius));
	PushF32(buf, static_cast<float>(u->sonarJamRadius));
	PushU8(buf, static_cast<uint8_t>(numAllies));
	for (int a = 0; a < numAllies; ++a)
		PushU16(buf, static_cast<uint16_t>(u->losStatus[a]));
	if (!continuous || buf != cache.sensors) {
		cache.sensors = buf;
		WriteUniTagged(s.uniFp, 0x05u, frame, uid, buf.data(), buf.size());
	}

	// 0x06 UNI_RESOURCES
	uint8_t res[TraceFiles::UNI_RES_BYTES];
	PutF32(res + 0, u->resourcesMake.metal);
	PutF32(res + 4, u->resourcesUse.metal);
	PutF32(res + 8, u->resourcesMake.energy);
	PutF32(res + 12, u->resourcesUse.energy);
	if (!continuous || std::memcmp(res, cache.res.data(), sizeof(res)) != 0) {
		std::memcpy(cache.res.data(), res, sizeof(res));
		WriteUniTagged(s.uniFp, 0x06u, frame, uid, res, sizeof(res));
	}

	// 0x07 UNI_STANCES
	const CCommandAI* cai = u->commandAI;
	const auto* mcai = dynamic_cast<const CMobileCAI*>(cai);
	const auto* builder = dynamic_cast<const CBuilder*>(u);
	const auto* factory = (builder == nullptr) ? dynamic_cast<const CFactory*>(u) : nullptr;
	const bool isAir = (hover != nullptr || strafe != nullptr);
	const bool autoLand = (hover != nullptr) ? hover->autoLand : ((strafe != nullptr) ? strafe->autoLand : false);
	const bool loopback = (strafe != nullptr) ? strafe->loopbackAttack : false;
	const bool isStunned = u->IsStunned();
	const bool isTransport = (u->unitDef != nullptr) && u->unitDef->IsTransportUnit();
	const uint16_t sbits = static_cast<uint16_t>(
		((cai != nullptr && cai->repeatOrders) ? 0x0001u : 0u) |
		(u->wantCloak ? 0x0002u : 0u) |
		(u->activated ? 0x0004u : 0u) |
		(u->useHighTrajectory ? 0x0008u : 0u) |
		(isAir ? 0x0010u : 0u) |
		(autoLand ? 0x0020u : 0u) |
		(loopback ? 0x0040u : 0u) |
		((builder != nullptr) ? 0x0080u : 0u) |
		((builder != nullptr && builder->inBuildStance) ? 0x0100u : 0u) |
		(u->isCloaked ? 0x0200u : 0u) |
		((isStunned || u->beingBuilt) ? 0x0400u : 0u) |
		(isStunned ? 0x0800u : 0u) |
		(u->beingBuilt ? 0x1000u : 0u) |
		(isTransport ? 0x2000u : 0u)
	);
	int32_t product = -1;
	if (builder != nullptr && builder->curBuild != nullptr)
		product = static_cast<int32_t>(builder->curBuild->id);
	else if (factory != nullptr && factory->curBuild != nullptr)
		product = static_cast<int32_t>(factory->curBuild->id);
	const int32_t carrier = (u->transporter != nullptr) ? static_cast<int32_t>(u->transporter->id) : -1;

	buf.clear();
	PushI32(buf, static_cast<int32_t>(u->fireState));
	PushI32(buf, static_cast<int32_t>(u->moveState));
	PushF32(buf, (mcai != nullptr) ? mcai->repairBelowHealth : -1.0f);
	PushU16(buf, sbits);
	PushI16(buf, static_cast<int16_t>(u->buildFacing));
	PushF32(buf, static_cast<float>(u->selfDCountdown));
	PushI32(buf, product);
	PushI32(buf, carrier);
	if (isTransport) {
		PushU16(buf, static_cast<uint16_t>(u->transportedUnits.size()));
		for (const CUnit::TransportedUnit& tu : u->transportedUnits)
			PushU32(buf, static_cast<uint32_t>(tu.unit->id));
	} else {
		PushU16(buf, 0u);
	}
	if (!continuous || buf != cache.stances) {
		cache.stances = buf;
		WriteUniTagged(s.uniFp, 0x07u, frame, uid, buf.data(), buf.size());
	}

	// 0x08 UNI_QUEUES
	buf.clear();
	const auto* fcai = dynamic_cast<const CFactoryCAI*>(cai);
	const bool isFac = (fcai != nullptr);
	PushU8(buf, isFac ? 1u : 0u);
	if (cai != nullptr) {
		const CCommandQueue& unitQ = isFac ? fcai->newUnitCommands : cai->commandQue;
		EncodeCommandQueue(buf, unitQ);
		if (isFac)
			EncodeCommandQueue(buf, fcai->commandQue);
	} else {
		PushU32(buf, 0u);
	}
	if (!continuous || buf != cache.queues) {
		cache.queues = buf;
		WriteUniTagged(s.uniFp, 0x08u, frame, uid, buf.data(), buf.size());
	}

	// 0x09 UNI_ARMAMENT_TARGETS
	buf.clear();
	const CWeapon* sw = u->stockpileWeapon;
	const auto* unitShield = static_cast<const CPlasmaRepulser*>(u->shieldWeapon);
	const uint8_t aflags = static_cast<uint8_t>(
		((sw != nullptr) ? 0x01u : 0u) |
		((unitShield != nullptr) ? 0x02u : 0u) |
		((unitShield != nullptr && unitShield->IsEnabled()) ? 0x04u : 0u)
	);
	PushU8(buf, aflags);
	const size_t nWpn = std::min<size_t>(u->weapons.size(), 255u);
	PushU8(buf, static_cast<uint8_t>(nWpn));
	if (sw != nullptr) {
		PushI32(buf, static_cast<int32_t>(sw->numStockpiled));
		PushI32(buf, static_cast<int32_t>(sw->numStockpileQued));
		PushF32(buf, sw->buildPercent);
	}
	if (unitShield != nullptr)
		PushF32(buf, unitShield->GetCurPower());
	for (size_t i = 0; i < nWpn; ++i) {
		const CWeapon* w = u->weapons[i];
		if (w == nullptr) {
			PushU8(buf, 0u);
			PushU8(buf, 0u);
			PushI32(buf, 0);
			PushI32(buf, 0);
			PushI32(buf, 0);
			continue;
		}
		const SWeaponTarget& tgt = w->GetCurrentTarget();
		const uint8_t wf = static_cast<uint8_t>(
			(w->angleGood ? 0x01u : 0u) |
			((w->reloadStatus <= frame) ? 0x02u : 0u) |
			(tgt.isUserTarget ? 0x04u : 0u)
		);
		uint8_t ttype = 0u;
		switch (tgt.type) {
			case Target_Unit: ttype = (tgt.unit != nullptr) ? 1u : 0u; break;
			case Target_Pos: ttype = 2u; break;
			case Target_Intercept: ttype = (tgt.intercept != nullptr) ? 3u : 0u; break;
			default: ttype = 0u; break;
		}
		PushU8(buf, wf);
		PushU8(buf, ttype);
		PushI32(buf, static_cast<int32_t>(w->reloadStatus));
		PushI32(buf, static_cast<int32_t>(w->salvoLeft));
		PushI32(buf, static_cast<int32_t>(w->numStockpiled));
		if (ttype == 1u) {
			PushU32(buf, static_cast<uint32_t>(tgt.unit->id));
		} else if (ttype == 3u) {
			PushU32(buf, static_cast<uint32_t>(tgt.intercept->id));
		} else if (ttype == 2u) {
			PushF3(buf, tgt.groundPos);
		}
	}
	if (!continuous || buf != cache.arm) {
		cache.arm = buf;
		WriteUniTagged(s.uniFp, 0x09u, frame, uid, buf.data(), buf.size());
	}

	// 0x0A UNI_WEAPON_STATE
	buf.clear();
	PushU8(buf, static_cast<uint8_t>(nWpn));
	for (size_t i = 0; i < nWpn; ++i) {
		const CWeapon* w = u->weapons[i];
		if (w == nullptr) {
			PushU8(buf, 0u);
			for (int k = 0; k < 10; ++k) PushF32(buf, 0.0f);
			continue;
		}
		const auto* slotShield = dynamic_cast<const CPlasmaRepulser*>(w);
		const uint8_t sf = static_cast<uint8_t>(
			((slotShield != nullptr) ? 0x01u : 0u) |
			((slotShield != nullptr && slotShield->IsEnabled()) ? 0x02u : 0u)
		);
		const float3* dir = &w->wantedDir;
		if (w->weaponDef != nullptr) {
			switch (w->weaponDef->projectileType) {
				case WEAPON_MISSILE_PROJECTILE:
				case WEAPON_TORPEDO_PROJECTILE:
				case WEAPON_STARBURST_PROJECTILE:
					dir = &w->weaponDir;
					break;
				default:
					break;
			}
		}
		PushU8(buf, sf);
		PushF32(buf, static_cast<float>(w->nextSalvo));
		PushF32(buf, static_cast<float>(w->reloadTime) * INV_GAME_SPEED);
		PushF32(buf, w->range);
		PushF32(buf, (slotShield != nullptr) ? slotShield->GetCurPower() : 0.0f);
		PushF3(buf, w->weaponMuzzlePos);
		PushF3(buf, *dir);
	}
	if (!continuous || buf != cache.wstate) {
		cache.wstate = buf;
		WriteUniTagged(s.uniFp, 0x0Au, frame, uid, buf.data(), buf.size());
	}

	// 0x0B UNI_EXTRA: lastAttacker, workerTask, unitRulesParams (sorted safe numeric/bool)
	buf.clear();
	PushI32(buf, (u->lastAttacker != nullptr) ? static_cast<int32_t>(u->lastAttacker->id) : -1);
	int32_t wCmd = 0;
	int32_t wTgt = -1;
	if (builder != nullptr) {
		if (builder->curBuild != nullptr) {
			wCmd = builder->curBuild->beingBuilt ? -static_cast<int32_t>(builder->curBuild->unitDef->id) : CMD_REPAIR;
			wTgt = static_cast<int32_t>(builder->curBuild->id);
		} else if (builder->curCapture != nullptr) {
			wCmd = CMD_CAPTURE;
			wTgt = static_cast<int32_t>(builder->curCapture->id);
		} else if (builder->curResurrect != nullptr) {
			wCmd = CMD_RESURRECT;
			wTgt = static_cast<int32_t>(builder->curResurrect->id + unitHandler.MaxUnits());
		} else if (builder->curReclaim != nullptr) {
			wCmd = CMD_RECLAIM;
			if (builder->reclaimingUnit) {
				const auto* ru = dynamic_cast<const CUnit*>(builder->curReclaim);
				if (ru != nullptr) wTgt = static_cast<int32_t>(ru->id);
			} else {
				const auto* rf = dynamic_cast<const CFeature*>(builder->curReclaim);
				if (rf != nullptr) wTgt = static_cast<int32_t>(rf->id + unitHandler.MaxUnits());
			}
		} else if (builder->helpTerraform != nullptr || builder->terraforming) {
			wCmd = CMD_RESTORE;
		}
	} else if (factory != nullptr && factory->curBuild != nullptr) {
		wCmd = factory->curBuild->beingBuilt ? -static_cast<int32_t>(factory->curBuild->unitDef->id) : CMD_REPAIR;
		wTgt = static_cast<int32_t>(factory->curBuild->id);
	}
	PushI32(buf, wCmd);
	PushI32(buf, wTgt);

	s.ruleEntries.clear();
	for (const auto& kv : u->modParams) {
		if (std::holds_alternative<std::string>(kv.second.value))
			continue;
		if (!SafeRuleKey(kv.first))
			continue;
		s.ruleEntries.push_back(&kv);
	}
	std::sort(s.ruleEntries.begin(), s.ruleEntries.end(), [](const auto* a, const auto* b) {
		return a->first < b->first;
	});
	const size_t nRules = std::min<size_t>(s.ruleEntries.size(), 65535u);
	PushU16(buf, static_cast<uint16_t>(nRules));
	for (size_t i = 0; i < nRules; ++i) {
		const auto& kv = *s.ruleEntries[i];
		const bool isBool = std::holds_alternative<bool>(kv.second.value);
		PushU8(buf, isBool ? 1u : 0u);
		PushU16(buf, static_cast<uint16_t>(kv.first.size()));
		buf.insert(buf.end(), kv.first.begin(), kv.first.end());
		if (isBool)
			PushU8(buf, std::get<bool>(kv.second.value) ? 1u : 0u);
		else
			PushF32(buf, std::get<float>(kv.second.value));
	}
	if (!continuous || buf != cache.extra) {
		cache.extra = buf;
		WriteUniTagged(s.uniFp, 0x0Bu, frame, uid, buf.data(), buf.size());
	}

	// 0x0C UNI_POS_ERROR (skip when posErrorVector == prev + prev_delta and leavesGhost/delta/mask unchanged)
	const uint8_t maskWords = static_cast<uint8_t>((numAllies + 31) / 32);
	buf.clear();
	PushU8(buf, u->leavesGhost ? 1u : 0u);
	PushF3(buf, u->posErrorVector);
	PushF3(buf, u->posErrorDelta);
	PushU8(buf, maskWords);
	for (uint8_t wi = 0; wi < maskWords; ++wi)
		PushU32(buf, u->posErrorMask[wi]);
	bool samePosErr = false;
	if (continuous && cache.posErr.size() == buf.size() && buf.size() >= 26) {
		uint8_t predicted[12];
		for (int k = 0; k < 3; ++k) {
			float v = 0.0f;
			float d = 0.0f;
			std::memcpy(&v, cache.posErr.data() + 1 + 4 * k, 4);
			std::memcpy(&d, cache.posErr.data() + 13 + 4 * k, 4);
			PutF32(predicted + 4 * k, v + d);
		}
		samePosErr = (buf[0] == cache.posErr[0])
			&& (std::memcmp(buf.data() + 1, predicted, 12) == 0)
			&& (std::memcmp(buf.data() + 13, cache.posErr.data() + 13, buf.size() - 13) == 0);
	}
	cache.posErr = buf;
	if (!samePosErr)
		WriteUniTagged(s.uniFp, 0x0Cu, frame, uid, buf.data(), buf.size());

	// 0x0D UNI_PATH (ground GetPathWayPoints on change)
	buf.clear();
	if (gmt != nullptr && gmt->pathID != 0 && pathManager != nullptr) {
		s.pathPts.clear();
		s.pathStarts.clear();
		pathManager->GetPathWayPoints(gmt->pathID, s.pathPts, s.pathStarts);
		PushU8(buf, 1u);
		PushU32(buf, static_cast<uint32_t>(s.pathPts.size()));
		for (const float3& pt : s.pathPts)
			PushF3(buf, pt);
	} else {
		PushU8(buf, 0u);
	}
	if (!continuous || buf != cache.path) {
		cache.path = buf;
		WriteUniTagged(s.uniFp, 0x0Du, frame, uid, buf.data(), buf.size());
	}
}

static void WriteHeightRect(TraceFiles& s, int frame, int x1, int z1, int x2, int z2)
{
	const int cx1 = std::max(0, x1);
	const int cz1 = std::max(0, z1);
	const int cx2 = std::min(x2, mapDims.mapx);
	const int cz2 = std::min(z2, mapDims.mapy);
	if (cx2 < cx1 || cz2 < cz1)
		return;

	uint8_t hdr[21];
	PutU8(hdr, 0x01u);
	PutI32(hdr + 1, frame);
	PutI32(hdr + 5, cx1);
	PutI32(hdr + 9, cz1);
	PutI32(hdr + 13, cx2);
	PutI32(hdr + 17, cz2);
	std::fwrite(hdr, 1, sizeof(hdr), s.hmpFp);

	std::vector<uint8_t>& buf = s.scratch;
	buf.clear();
	for (int iz = cz1; iz <= cz2; ++iz) {
		const float z = static_cast<float>(iz * SQUARE_SIZE);
		for (int ix = cx1; ix <= cx2; ++ix) {
			const float x = static_cast<float>(ix * SQUARE_SIZE);
			PushF32(buf, CGround::GetHeightReal(x, z, true));
			PushF32(buf, CGround::GetOrigHeight(x, z));
		}
	}
	const int maxIndex = (mapDims.hmapx * mapDims.hmapy) - 1;
	const uint8_t* typeMap = readMap->GetTypeMapSynced();
	for (int iz = cz1; iz <= cz2; ++iz) {
		if ((iz & 1) != 0)
			continue;
		const float z = static_cast<float>(iz * SQUARE_SIZE);
		const int tiz = std::clamp(static_cast<int>(std::clamp(z, 0.0f, float3::maxzpos) / (SQUARE_SIZE * 2)), 0, mapDims.hmapy - 1);
		for (int ix = cx1; ix <= cx2; ++ix) {
			if ((ix & 1) != 0)
				continue;
			const float x = static_cast<float>(ix * SQUARE_SIZE);
			const float3 normal = CGround::GetSmoothNormal(x, z, true);
			const float slope = CGround::GetSlope(x, z, true);
			const int tix = std::clamp(static_cast<int>(std::clamp(x, 0.0f, float3::maxxpos) / (SQUARE_SIZE * 2)), 0, mapDims.hmapx - 1);
			const int sqrIndex = std::min(maxIndex, (mapDims.hmapx * tiz) + tix);
			const int ttIndex = typeMap[sqrIndex];
			const CMapInfo::TerrainType& tt = mapInfo->terrainTypes[ttIndex];
			PushF3(buf, normal);
			PushF32(buf, slope);
			PushI32(buf, ttIndex);
			PushF32(buf, metalMap.GetMetalAmount(tix, tiz));
			PushF32(buf, tt.hardness);
			PushF32(buf, tt.tankSpeed);
			PushF32(buf, tt.kbotSpeed);
			PushF32(buf, tt.hoverSpeed);
			PushF32(buf, tt.shipSpeed);
		}
	}
	if (!buf.empty())
		std::fwrite(buf.data(), 1, buf.size(), s.hmpFp);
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
	const bool doUni = (s.uniFp != nullptr) && s.uniWin.Contains(frame);
	const bool doHmp = (s.hmpFp != nullptr) && s.hmpWin.Contains(frame);
	if (!doGmt && !doAir && !doWpn && !doUni && !doHmp) {
		if (s.hmpFp != nullptr)
			s.dirtyHeightRects.clear();
		return;
	}

	const int numAllies = doUni ? std::min<int>(teamHandler.ActiveAllyTeams(), 255) : 0;
	if (doUni) {
		Access::WriteRadarErrIfChanged(s, frame, numAllies);
		s.uniCurrActive.clear();
	}
	if (doWpn)
		s.wpnCurrActive.clear();

	uint32_t airUnitsSeen = 0;
	uint32_t slotsSeen = 0;
	uint32_t uniSeen = 0;
	if (doGmt || doAir || doWpn || doUni) {
		for (const CUnit* u : unitHandler.GetActiveUnits()) {
			if (doGmt)
				Access::WriteGroundMove(s, frame, u);
			if (doAir)
				airUnitsSeen += Access::WriteAirMove(s, frame, u);
			if (doWpn)
				slotsSeen += Access::WriteWeapons(s, frame, u);
			if (doUni) {
				Access::WriteUnitState(s, frame, numAllies, u);
				++uniSeen;
			}
		}
	}

	if (doAir) {
		uint8_t mark[9];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU32(mark + 5, airUnitsSeen);
		std::fwrite(mark, 1, sizeof(mark), s.airFp);
	}

	if (doWpn) {
		std::vector<uint32_t> stopped;
		for (uint32_t uid : s.wpnPrevActive) {
			if (uid < s.wpnCache.size() && s.wpnCache[uid].lastFrame == frame - 1) {
				stopped.push_back(uid);
				s.wpnCache[uid].slots.clear();
				s.wpnCache[uid].lastFrame = std::numeric_limits<int>::min();
			}
		}
		std::sort(stopped.begin(), stopped.end());
		for (uint32_t uid : stopped) {
			uint8_t stopRec[9];
			PutU8(stopRec, 0x02u);
			PutI32(stopRec + 1, frame);
			PutI32(stopRec + 5, static_cast<int32_t>(uid));
			std::fwrite(stopRec, 1, sizeof(stopRec), s.wpnFp);
		}
		s.wpnPrevActive.swap(s.wpnCurrActive);

		uint8_t mark[9];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU32(mark + 5, slotsSeen);
		std::fwrite(mark, 1, sizeof(mark), s.wpnFp);
	}

	if (doUni) {
		std::vector<uint32_t> stopped;
		for (uint32_t uid : s.uniPrevActive) {
			if (uid < s.uniCache.size() && s.uniCache[uid].lastFrame == frame - 1) {
				stopped.push_back(uid);
				s.uniCache[uid].lastFrame = std::numeric_limits<int>::min();
			}
		}
		std::sort(stopped.begin(), stopped.end());
		for (uint32_t uid : stopped) {
			uint8_t stopRec[9];
			PutU8(stopRec, 0x02u);
			PutI32(stopRec + 1, frame);
			PutI32(stopRec + 5, static_cast<int32_t>(uid));
			std::fwrite(stopRec, 1, sizeof(stopRec), s.uniFp);
		}
		s.uniPrevActive.swap(s.uniCurrActive);

		uint8_t mark[9];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU32(mark + 5, uniSeen);
		std::fwrite(mark, 1, sizeof(mark), s.uniFp);
	}

	if (doHmp) {
		uint32_t rectsWritten = 0;
		if (!s.hmpInitialWritten && frame == 0) {
			Access::WriteHeightRect(s, frame, 0, 0, mapDims.mapx, mapDims.mapy);
			s.hmpInitialWritten = true;
			++rectsWritten;
		}
		for (const TraceFiles::HeightRect& r : s.dirtyHeightRects) {
			Access::WriteHeightRect(s, frame, r.x1, r.z1, r.x2, r.z2);
			++rectsWritten;
		}
		s.dirtyHeightRects.clear();
		uint8_t mark[9];
		PutU8(mark, 0x04u);
		PutI32(mark + 1, frame);
		PutU32(mark + 5, rectsWritten);
		std::fwrite(mark, 1, sizeof(mark), s.hmpFp);
	} else if (s.hmpFp != nullptr) {
		s.dirtyHeightRects.clear();
	}
}

} // namespace ReadOnlyTrace
