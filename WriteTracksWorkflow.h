// ============================================================================
// WriteTracksWorkflow.h - Write ripped track files to disc using the
// pregap layout of the disc currently in the drive.
// ============================================================================
#pragma once

#include "OpticalDrive.h"
#include <string>

// Write WAV/FLAC tracks with the current source disc's measured pregaps.
// Select the writer up front, verify the source around audio capture, then
// swap media or switch drives only after validating the complete image.
// outDriveOrMediaChanged invalidates the cached TOC even on early failure.
void RunWriteTracksWorkflow(OpticalDrive& copier, DiscInfo& disc,
	const std::wstring& workDir, wchar_t& audioDrive,
	int* outStatus = nullptr,
	bool* outDriveOrMediaChanged = nullptr);
