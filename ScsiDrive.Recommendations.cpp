// ============================================================================
// ScsiDrive.Recommendations.cpp - User-friendly drive recommendations
// ============================================================================
#include "ScsiDrive.h"
#include "DriveTypes.h"
#include "ConsoleColor.h"
#include "ConsoleFormat.h"
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cctype>

// ── ASCII-safe symbols for console output ───────────────────────────────────
static constexpr const char* SYM_STAR = "*";   // was \u2605 (★)
static constexpr const char* SYM_BULL = "-";   // was \u2022 (•)

// ── Helper: Normalize vendor/model strings ──────────────────────────────────
static void NormalizeString(std::string& s) {
	// Trim leading/trailing whitespace
	size_t start = s.find_first_not_of(" \t\r\n");
	size_t end = s.find_last_not_of(" \t\r\n");
	if (start == std::string::npos) {
		s.clear();
		return;
	}
	s = s.substr(start, end - start + 1);

	// Convert to uppercase
	std::transform(s.begin(), s.end(), s.begin(),
		[](unsigned char c) { return static_cast<char>(std::toupper(c)); });
}

DriveTier ScsiDrive::GetDriveTier(std::string* outFamilyName) const {
	// Curated wins: any exact knownDriveConfigs hit beats a family match.
	DriveSpecificConfig cfg;
	if (GetDriveSpecificConfig(cfg)) {
		return DriveTier::Curated;
	}

	std::string vendor, model;
	const_cast<ScsiDrive*>(this)->GetDriveInfo(vendor, model);
	NormalizeString(vendor);
	NormalizeString(model);

	for (const auto& fam : knownDriveFamilies) {
		std::string fv = fam.vendorPattern;
		std::string fm = fam.modelPattern;
		NormalizeString(fv);
		NormalizeString(fm);
		if (vendor == fv && model.find(fm) != std::string::npos) {
			if (outFamilyName) *outFamilyName = fam.familyName;
			return DriveTier::KnownGoodFamily;
		}
	}
	return DriveTier::Unknown;
}

static bool FindConfig(std::string vendor, std::string model, DriveSpecificConfig& config) {
	// Normalize strings (trim, uppercase)
	NormalizeString(vendor);
	NormalizeString(model);

	// Search known configurations
	for (const auto& knownConfig : knownDriveConfigs) {
		std::string knownVendor = knownConfig.vendor;
		std::string knownModel = knownConfig.model;
		NormalizeString(knownVendor);
		NormalizeString(knownModel);

		// Match vendor exactly and model with substring match
		if (vendor == knownVendor && model.find(knownModel) != std::string::npos) {
			config = knownConfig;
			return true;
		}
	}

	return false;
}

bool ScsiDrive::GetDriveSpecificConfig(DriveSpecificConfig& config) const {
    std::string vendor, model;
    return const_cast<ScsiDrive*>(this)->GetDriveInfo(vendor,model) && FindConfig(vendor,model,config);
}

void ScsiDrive::DisplayDriveRecommendations(const DriveCapabilities& caps,
    const DriveCharacterization& observed) {
    if (!observed.readCdAudio) return;
    std::cout << "\n--- Ripping advice ---\n";
    if (!observed.stableRepeatedReads || (observed.seekAttempted && !observed.matchingSeekReread)) {
        std::cout << "  Use secure rereads and verify the rip. The sample was inconsistent or incomplete.\n"
                     "  This test cannot isolate the cause to the disc or the drive.\n";
        return;
    }
    std::cout << "  Verify the rip independently. A matching sample cannot guarantee the whole disc.\n";
    DriveSpecificConfig config;
    if (!FindConfig(caps.vendor,caps.model,config)) return;
    if (config.recommendedReadSpeed > 0) {
        int selected = 0;
        for (int speed : caps.supportedReadSpeeds)
            if (speed <= config.recommendedReadSpeed && speed > selected) selected = speed;
        if (selected)
            std::cout << "  Suggested measured speed " << selected << " kB/s (about "
                << (selected+CD_SPEED_1X/2)/CD_SPEED_1X << "x CD)\n";
    }
    if (config.readOffset)
        std::cout << "  Model read offset " << config.readOffset << " samples\n";
    if (config.hasJitterIssues || config.disableC2ErrorReporting)
        std::cout << "  Model guidance favors secure reads with independent verification.\n";
}

std::string ScsiDrive::GetDriveRecommendationText() const {
	DriveSpecificConfig config;
	if (!GetDriveSpecificConfig(config)) {
		return "";
	}

	std::ostringstream oss;

	if (config.optimizedForBurst && config.forceAccurateStream) {
		oss << SYM_STAR << " BURST MODE recommended (Accurate Stream + optimized buffering)";
	}
	else if (config.forceAccurateStream) {
		oss << "Standard mode recommended (Accurate Stream)";
	}
	else if (config.hasJitterIssues) {
		oss << "Secure mode recommended (jitter issues detected)";
	}
	else {
		oss << "Secure/Paranoid mode recommended for best quality";
	}

	if (config.readOffset != 0) {
		oss << " " << SYM_BULL << " Offset: " << (config.readOffset > 0 ? "+" : "") << config.readOffset;
	}

	return oss.str();
}
