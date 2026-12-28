// Menu 25. All output comes from the captured identity. Rendering a report
// must never initiate a feature test or update a capability cache.
#include "OpticalDrive.h"
#include <iostream>
#include <sstream>

namespace {
const char* FamilyName(ChipsetFamily family) {
    switch (family) {
    case ChipsetFamily::MediaTek: return "MediaTek";
    case ChipsetFamily::Panasonic: return "Panasonic";
    case ChipsetFamily::Philips: return "Philips";
    case ChipsetFamily::Sony: return "Sony";
    case ChipsetFamily::Plextor: return "Plextor (Sanyo-derived)";
    case ChipsetFamily::Pioneer: return "Pioneer";
    case ChipsetFamily::NEC: return "NEC/Renesas";
    default: return "Unknown";
    }
}
}

bool OpticalDrive::DetectChipset(ChipsetInfo& info) {
    return m_drive.DetectChipset(info);
}

void OpticalDrive::PrintChipsetInfo(const ChipsetInfo& info) {
    std::ostringstream report;
    report << "\n=== Chipset / controller report ===\n"
           << "  Drive              ";
    if (!info.vendor.empty()) report << info.vendor << ' ';
    report << info.model << "\n"
           << "  Firmware           " << (info.firmware.empty() ? "Unknown" : info.firmware) << "\n\n";
    if (info.family!=ChipsetFamily::Unknown) {
        report << "  Likely controller  " << FamilyName(info.family);
        if (!info.controllerModel.empty()) report << ' ' << info.controllerModel;
        report << "\n";
        if (!info.oem.empty()) report << "  Likely OEM         " << info.oem << "\n";
        report << "  Model match        " << info.vendor << ' ' << info.matchedSeries;
        if (!info.controllerModel.empty())
            report << "\n  The model specification lists this chip. The installed chip is unverified.\n";
        else
            report << " series\n  The model suggests this family. The exact chip is unverified.\n";
    } else {
        report << "  Controller         Unknown\n"
               << (info.virtualDrive ? "  Windows reports a virtual drive. Its physical controller is unknown.\n"
                                     : "  No matching controller entry for this model.\n");
    }
    report << "\n  Device bus         " << (info.deviceBus.empty() ? "Unknown" : info.deviceBus) << "\n";
    if (!info.adapterBus.empty() && info.adapterBus!=info.deviceBus)
        report << "  Adapter bus        " << info.adapterBus << "\n";
    report << "  USB attachment     ";
    switch (info.usb) {
    case ChipsetInfo::Usb::Yes: report << "Yes\n  USB bridge model   Unknown\n"; break;
    case ChipsetInfo::Usb::No: report << "No\n"; break;
    case ChipsetInfo::Usb::Conflicting: report << "Unknown (conflicting bus reports)\n"; break;
    default: report << "Unknown\n"; break;
    }
    report << "\n  Audio extraction and C2 reporting were not tested.\n"
           << "  Use menu 20 for drive capabilities and menu 22 for C2 validation.\n";
    std::cout << report.str();
}
