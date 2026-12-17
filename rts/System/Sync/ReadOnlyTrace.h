/* This file is part of the Spring engine (GPL v2 or later), see LICENSE.html */

#ifndef READ_ONLY_TRACE_H
#define READ_ONLY_TRACE_H

#include <cstdint>
#include <source_location>

class CSolidObject;

namespace QTPFS {
	struct IPath;
}

namespace ReadOnlyTrace {
	enum QtpfsKind : uint8_t {
		QTPFS_FAILED = 0,
		QTPFS_RAW = 1,
		QTPFS_PARTIAL = 2,
		QTPFS_FULL = 3,
		QTPFS_IMMEDIATE = 4,
		QTPFS_REQUEST = 5,
	};

	void OnRngSeed(uint64_t seed, bool init, uint64_t genState, const std::source_location& loc);
	void OnRngDraw(uint32_t bound, uint32_t result, uint64_t genState, const std::source_location& loc);
	void OnQtpfsPath(const QTPFS::IPath* path, bool found, QtpfsKind kind);
	void OnQtpfsRequest(const CSolidObject* owner, unsigned int pathId, int pathType, float radius, float srcX, float srcZ, float goalX, float goalZ);
	void OnHeightMapSynced(int x1, int z1, int x2, int z2);
	void OnSimFrameEnd();
}

#endif // READ_ONLY_TRACE_H
