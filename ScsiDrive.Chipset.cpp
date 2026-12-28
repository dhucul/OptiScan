// Menu 25. Use identity data only. A drive model is a clue to the OEM
// controller, never proof of support for a particular vendor command.
#define NOMINMAX
#include "ScsiDrive.h"
#include "ScsiFieldPointer.h"
#include "StorageDescriptor.h"
#include <string_view>

namespace {
using Family = ChipsetFamily;
struct ModelRule {
    std::string_view vendor, prefix;
    Family family;
    std::string_view oem = {};
};

// Require a model series. A brand alone cannot distinguish OEM variants.
constexpr ModelRule models[] = {
    {"PLEXTOR","PX-708",Family::Plextor},
    {"PLEXTOR","PX-712",Family::Plextor},
    {"PLEXTOR","PX-716",Family::Plextor},
    {"PLEXTOR","PX-755",Family::Plextor},
    {"PLEXTOR","PX-760",Family::Plextor},
    {"PLEXTOR","PX-W",Family::Plextor},
    {"PLEXTOR","PX-880",Family::MediaTek,"Philips-LiteOn (PLDS)"},
    {"PLEXTOR","PX-890",Family::MediaTek,"Philips-LiteOn (PLDS)"},
    {"PLEXTOR","PX-891",Family::MediaTek,"Philips-LiteOn (PLDS)"},
    {"LITE-ON","IHAS",Family::MediaTek,"LiteOn"},
    {"LITE-ON","IHBS",Family::MediaTek,"LiteOn"},
    {"LITE-ON","LH-",Family::MediaTek,"LiteOn"},
    {"PLDS","DH-",Family::MediaTek,"Philips-LiteOn (PLDS)"},
    {"PIONEER","BDR-",Family::Pioneer},
    {"PIONEER","DVR-",Family::Pioneer},
    {"ASUS","BW-",Family::MediaTek},
    {"ASUS","DRW-",Family::MediaTek},
    {"TSSTCORP","CDDVDW",Family::MediaTek},
    {"TSSTCORP","BDDVDRW",Family::MediaTek},
    {"SONY","AD-",Family::NEC,"Sony Optiarc"},
    {"SONY","AW-",Family::NEC,"Sony Optiarc"},
    {"SONY","DW-",Family::NEC,"Sony Optiarc"},
    {"SONY","DDU",Family::Sony},
    {"SONY","CDU",Family::Sony},
    {"OPTIARC","AD-",Family::NEC},
    {"NEC","ND-",Family::NEC},
    {"MATSHITA","UJ-",Family::Panasonic},
    {"HL-DT-ST","DVDRAM GP",Family::Panasonic},
    {"HL-DT-ST","DVDRAM",Family::MediaTek},
    {"HL-DT-ST","BD-RE",Family::MediaTek},
    {"PHILIPS","CDD",Family::Philips}
};

bool ReadField(const BYTE* data, size_t count, std::string& field) {
    while (count && (data[count-1]==' ' || !data[count-1])) --count;
    while (count && *data==' ') { ++data; --count; }
    for (size_t i=0; i<count; ++i) if (data[i]<32 || data[i]>126) return false;
    field.assign(reinterpret_cast<const char*>(data), count);
    return true;
}

std::string Normalize(std::string_view text) {
    std::string result;
    for (char c : text) {
        if (c==' ' && !result.empty() && result.back()==' ') continue;
        result += c>='a' && c<='z' ? char(c-'a'+'A') : c;
    }
    return result;
}

void MatchModel(ChipsetInfo& info) {
    if (info.virtualDrive) return;
    auto vendor = Normalize(info.vendor);
    if (vendor=="LITEON") vendor="LITE-ON";
    if (vendor=="_NEC") vendor="NEC";
    const auto normalized = Normalize(info.model);
    std::string_view model = normalized;
    std::string_view designator;
    // Strip only known product designators. Preserve the raw display string
    // and the designators that are part of a rule, such as LG's DVDRAM GP.
    for (std::string_view tag : {"DVDR ", "DVDRW ", "DVD RW ", "DVD-RW ", "DVD-ROM ",
                                 "CD-R ", "CD-RW ", "CD-ROM ", "BD-RW ", "BD-ROM "}) {
        if (model.starts_with(tag)) {
            designator = tag;
            model.remove_prefix(tag.size());
            break;
        }
    }
    // Lite-On DH-24AFSH (iHAS124 F) engineering specification, v2.0, section 6.
    // CL99 and CL9P both report ATAPI. Only this exact model and revision
    // identify the specified chip. Keep other ATAPI devices unclassified.
    if ((vendor=="ATAPI" || vendor=="LITE-ON") && model=="IHAS124 F") {
        // A contradictory product type also rules out the generic iHAS fallback.
        if (!designator.empty() && designator!="DVDR " && designator!="DVDRW " &&
            designator!="DVD RW " && designator!="DVD-RW ") return;
        info.family=Family::MediaTek;
        info.controllerModel="MT1862";
        info.matchedSeries="iHAS124 F";
        info.oem="LiteOn";
        return;
    }
    const ModelRule* match = nullptr;
    for (const auto& rule : models) {
        if (vendor!=rule.vendor || !model.starts_with(rule.prefix)) continue;
        // PX-7600 is a different model, not a suffix of PX-760.
        if (rule.prefix.back()>='0' && rule.prefix.back()<='9' && model.size()>rule.prefix.size()) {
            const auto next = model[rule.prefix.size()];
            if (next>='0' && next<='9') continue;
        }
        if (!match || rule.prefix.size()>match->prefix.size()) match=&rule;
    }
    if (match) {
        info.family = match->family;
        info.matchedSeries = match->prefix;
        info.oem = match->oem;
    }
}

const char* BusName(unsigned bus) {
    switch (bus) {
    case BusTypeUsb: return "USB";
    case BusTypeAta: return "ATA";
    case BusTypeSata: return "SATA";
    case BusTypeAtapi: return "ATAPI";
    case BusTypeScsi: return "SCSI";
    case BusTypeSas: return "SAS";
    case BusTypeRAID: return "RAID";
    case BusTypeiScsi: return "iSCSI";
    case BusType1394: return "IEEE 1394";
    case BusTypeVirtual: return "Virtual";
    case BusTypeFileBackedVirtual: return "File-backed virtual";
    case BusTypeNvme: return "NVMe";
    default: return "";
    }
}

void DescribeBus(ChipsetInfo& info, unsigned device, unsigned adapter) {
    info.deviceBus = BusName(device);
    info.adapterBus = BusName(adapter);
    auto isVirtual = [](unsigned bus) { return bus==BusTypeVirtual || bus==BusTypeFileBackedVirtual; };
    info.virtualDrive = isVirtual(device) || isVirtual(adapter);
    // Windows can expose a translated bus at one layer. Retain both
    // observations and avoid inferring a physical cable from SCSI or RAID.
    using Usb = ChipsetInfo::Usb;
    auto usb = [](unsigned bus) {
        switch (bus) {
        case BusTypeUsb: return Usb::Yes;
        case BusTypeAta: case BusTypeSata: case BusTypeAtapi: case BusTypeSas:
        case BusType1394: case BusTypeNvme: return Usb::No;
        default: return Usb::Unknown;
        }
    };
    const auto a = usb(adapter), d = usb(device);
    if (a!=Usb::Unknown && d!=Usb::Unknown && a!=d) info.usb=Usb::Conflicting;
    else if (!info.virtualDrive) info.usb = d!=Usb::Unknown ? d : a;
}
} // namespace

bool ScsiDrive::DetectChipset(ChipsetInfo& info) {
    info = {};
    const auto session = OpenSession();
    const auto handle = m_handle;
    const auto current = [&] {
        return IsOpen() && OpenSession()==session && m_handle==handle && !MonitoredReadStopped();
    };
    if (!current()) return false;

    BYTE cdb[6]{0x12,0,0,0,96,0}, data[96]{};
    DWORD transferred=0;
    ScsiCommandSense sense;
    if (!SendSCSIWithDetails(cdb,6,data,sizeof(data),sense,true,10,&transferred) ||
        !current() || ((sense.key || sense.response) && !sense.Current()) || sense.key>1 ||
        transferred>sizeof(data) || transferred<36 || data[4]<31 || data[0]!=0x05 ||
        transferred<(std::min)(sizeof(data),size_t(5)+data[4]))
        return false;

    ChipsetInfo result;
    if (!ReadField(data+8,8,result.vendor) || !ReadField(data+16,16,result.model) ||
        !ReadField(data+32,4,result.firmware) || result.model.empty()) return false;

    BYTE buffer[4096]{};
    if (!current()) return false;
    const auto deviceBytes = StorageDescriptor::Query(handle,StorageDeviceProperty,buffer);
    if (!current()) return false;
    const auto device = StorageDescriptor::Parse<STORAGE_DEVICE_DESCRIPTOR>(buffer,deviceBytes);
    const auto adapterBytes = StorageDescriptor::Query(handle,StorageAdapterProperty,buffer);
    if (!current()) return false;
    const auto adapter = StorageDescriptor::Parse<STORAGE_ADAPTER_DESCRIPTOR>(buffer,adapterBytes);
    DescribeBus(result, device ? unsigned(device->BusType) : 0u,
                        adapter ? unsigned(adapter->BusType) : 0u);
    MatchModel(result);
    if (!current()) return false;
    info = std::move(result);
    return true;
}
