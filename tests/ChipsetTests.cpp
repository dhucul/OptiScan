// Menu 25 with simulated SCSI and Windows property replies. No real handles.
#define NOMINMAX
#include "../OpticalDrive.h"
#include "../Drive.h"
#include "../DriveSelection.h"
#include "../GuiInput.h"
#include "../ScsiFieldPointer.h"
#include "../StorageDescriptor.h"
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace Accessibility { bool IsEnabled() { return true; } }

namespace {
int trackRequests=0, selection=2;
std::wstring opened;
std::string choices;
}

HANDLE OpenDriveHandle(wchar_t letter) {
    opened+=letter;
    return CreateEventW(nullptr,FALSE,FALSE,nullptr);
}
std::string GetDriveName(HANDLE) { return "Simulated drive"; }
int GetAudioTrackCount(HANDLE,int) { ++trackRequests;return 19; }
int GuiInput::PromptInt(const char*,const char* message,int,int,int,bool* ok) {
    choices=message;
    *ok=selection!=0;
    return selection;
}

namespace {
using Family = ChipsetFamily;
using Usb = ChipsetInfo::Usb;
enum class Change { None, Cancel, Reopen, Close };
struct Device {
    std::string vendor="PLEXTOR", model="PX-891SAF PLUS", firmware="1.KN", extra;
    BYTE peripheral=5, additional=31;
    DWORD bytes=36;
    ScsiCommandSense sense{0,0,0,0,false,{}};
    bool ok=true;
    STORAGE_BUS_TYPE bus=BusTypeSata, adapter=BusTypeSata;
    DWORD deviceBytes=128, deviceSize=128, adapterBytes=128, adapterSize=128;
    std::string descriptorVendor="PLEXTOR", descriptorProduct="PX-891SAF PLUS";
    int calls=0, inquiries=0, properties=0, tlaCalls=0;
    int interruptAt=-1;
    Change change=Change::None;
    bool qcheck=false, allowTla=false;
    std::string tla="0301";
    DWORD tlaBytes=16;
} dev;

int failures=0;
void check(bool ok,const std::string& label) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n';
    if (!ok) ++failures;
}
ScsiDrive* active=nullptr;
void step() {
    if (++dev.calls!=dev.interruptAt) return;
    switch (dev.change) {
    case Change::Cancel: g_interrupt.SetInterrupted(true); break;
    case Change::Reopen: active->Open(L'Y'); break;
    case Change::Close: active->Close(); break;
    default: break;
    }
}

void deviceData(std::span<BYTE> bytes,STORAGE_DEVICE_DESCRIPTOR descriptor) {
    std::memcpy(bytes.data(),&descriptor,sizeof(descriptor));
}
} // namespace

bool ScsiDrive::Open(wchar_t letter) {
    ++m_openSession;
    m_handle=nullptr;
    m_driveLetter=letter;
    m_qcheckProbed=dev.qcheck ? 1 : -1;
    active=this;
    return true;
}
void ScsiDrive::Close() {
    m_handle=INVALID_HANDLE_VALUE;
    if (active==this) active=nullptr;
}
bool ScsiDrive::IsPlextor() { throw std::runtime_error("unexpected active capability query"); }
bool ScsiDrive::SendSCSIWithSense(void*,BYTE,void*,DWORD,BYTE*,BYTE*,BYTE*,bool,DWORD,DWORD*) {
    throw std::runtime_error("unexpected vendor probe");
}
bool ScsiDrive::SendSCSIWithDetails(void* command,BYTE length,void* data,DWORD size,
                                  ScsiCommandSense& sense,bool in,DWORD,DWORD* got) {
    const auto* c=static_cast<const BYTE*>(command);
    auto* p=static_cast<BYTE*>(data);
    if (!in || !got || !p) throw std::runtime_error("unexpected transfer");
    step();
    if (dev.allowTla && length==12 && c[0]==0xf1 && c[1]==9 && c[8]==16 && size==16) {
        ++dev.tlaCalls;
        sense={};sense.key=0;
        *got=dev.tlaBytes;
        std::memcpy(p,dev.tla.data(),(std::min)(size_t(16),dev.tla.size()));
        return true;
    }
    const BYTE inquiry[]{0x12,0,0,0,96,0};
    if (length!=sizeof(inquiry) || std::memcmp(c,inquiry,sizeof(inquiry)) || size!=96)
        throw std::runtime_error("identification must issue only standard INQUIRY");
    ++dev.inquiries;
    std::memset(p,0,size);
    p[0]=dev.peripheral;
    p[4]=dev.additional;
    auto field=[&](size_t offset,size_t n,const std::string& value) {
        std::memset(p+offset,' ',n);
        std::memcpy(p+offset,value.data(),(std::min)(n,value.size()));
    };
    field(8,8,dev.vendor);
    field(16,16,dev.model);
    field(32,4,dev.firmware);
    field(36,20,dev.extra);
    sense=dev.sense;
    *got=dev.bytes;
    return dev.ok;
}

DWORD StorageDescriptor::Query(HANDLE, STORAGE_PROPERTY_ID property, std::span<BYTE> buffer) {
    step();
    ++dev.properties;
    if (buffer.size()<128) throw std::runtime_error("unexpected descriptor buffer");
    std::fill(buffer.begin(),buffer.end(),BYTE{});
    if (property==StorageDeviceProperty) {
        STORAGE_DEVICE_DESCRIPTOR d{};
        d.Version=sizeof(d);d.Size=dev.deviceSize;d.BusType=dev.bus;
        d.VendorIdOffset=64;d.ProductIdOffset=88;
        deviceData(buffer,d);
        std::memcpy(buffer.data()+64,dev.descriptorVendor.data(),dev.descriptorVendor.size());
        std::memcpy(buffer.data()+88,dev.descriptorProduct.data(),dev.descriptorProduct.size());
        return dev.deviceBytes;
    }
    if (property!=StorageAdapterProperty) throw std::runtime_error("unexpected property");
    STORAGE_ADAPTER_DESCRIPTOR d{};
    d.Version=sizeof(d);d.Size=dev.adapterSize;d.BusType=static_cast<decltype(d.BusType)>(dev.adapter);
    std::memcpy(buffer.data(),&d,sizeof(d));
    return dev.adapterBytes;
}

namespace {
struct Result {
    bool ok=false;
    ChipsetInfo info;
    std::string text;
    bool has(const char* pattern) const { return text.find(pattern)!=std::string::npos; }
    bool cleanFailure() const {
        return !ok && info.family==Family::Unknown && info.model.empty() &&
            info.vendor.empty() && info.deviceBus.empty() && text.empty();
    }
};

Result identify(Device input={},bool cancelled=false) {
    dev=std::move(input);
    g_interrupt.SetInterrupted(cancelled);
    OpticalDrive optical;
    optical.Open(L'X');
    Result r;
    r.info.family=Family::Pioneer;
    r.info.model="stale";
    r.ok=optical.DetectChipset(r.info);
    if (r.ok) {
        const int before=dev.calls;
        auto render=[&] {
            std::ostringstream output;
            auto* previous=std::cout.rdbuf(output.rdbuf());
            OpticalDrive::PrintChipsetInfo(r.info);
            std::cout.rdbuf(previous);
            return output.str();
        };
        r.text=render();
        if (render()!=r.text || before!=dev.calls || !optical.GetDriveRef().IsOpen())
            throw std::runtime_error("rendering must be repeatable and never call the drive");
    }
    g_interrupt.SetInterrupted(false);
    return r;
}

void picker() {
    const std::vector<wchar_t> drives{L'D',L'G',L'J'};
    std::ostringstream console;
    auto* old=std::cout.rdbuf(console.rdbuf());
    const auto picked=SelectAudioDrive(drives,DriveInspection::Chipset);
    const bool listed=opened==L"DGJ" && choices.find("[G:] Simulated drive")!=std::string::npos &&
        choices.find("tracks")==std::string::npos && !trackRequests;
    selection=0;
    const auto cancelled=SelectAudioDrive(drives,DriveInspection::Chipset);
    const bool stopped=g_interrupt.IsInterrupted();
    opened.clear();
    const auto second=SelectAudioDrive(drives,DriveInspection::Chipset);
    const bool noMore=opened.empty() && !trackRequests;
    g_interrupt.SetInterrupted(false);
    selection=1;
    const auto capability=SelectAudioDrive(drives,DriveInspection::Capabilities);
    std::cout.rdbuf(old);
    check(picked==L'G' && listed,"hardware picker offers every drive without touching media");
    check(!cancelled && stopped,"picker cancellation never substitutes the default drive");
    check(!second && noMore,"cancelled picker performs no further drive queries");
    check(capability==L'D' && trackRequests==3,"capabilities picker retains track counts");
}

void models() {
    auto r=identify();
    check(r.ok && r.info.family==Family::MediaTek && r.has("PLEXTOR PX-891SAF PLUS") && r.has("1.KN") &&
          r.has("Philips-LiteOn") && r.has("PX-891 series") && r.has("unverified"),
          "PX-891SAF PLUS shows a model estimate, its source and the reported revision");
    check(dev.inquiries==1 && dev.properties==2 && dev.calls==3 && !dev.tlaCalls &&
          !r.has("0xF3") && !r.has("confirmed") && !r.has("%"),
          "no scan, seek, EEPROM, numerical confidence or inferred vendor-command support");
    check(r.has("were not tested") && r.has("menu 20") && r.has("menu 22") &&
          !r.has("No known") && !r.has("Adequate"),"capability guidance contains no audio verdict");
    struct Example { const char* vendor; const char* model; Family family; };
    for (const auto& row : std::initializer_list<Example>{
        {"PLEXTOR","PX-760A",Family::Plextor},{"PLEXTOR","DVDR   PX-760A",Family::Plextor},
        {"plextor"," dvdr px-716a",Family::Plextor},{"PLEXTOR","DVDR PX-891SAF",Family::MediaTek},
        {"PLEXTOR","PX-7600",Family::Unknown},{"PLEXTOR","DVDR UNMAPPED",Family::Unknown},
        {"PLEXTOR","UNMAPPED",Family::Unknown},{"PIONEER","BD-RW BDR-S13U",Family::Pioneer},
        {"PIONEER","BD-RW OTHER",Family::Unknown},{"LITEON","DVDRW iHAS124",Family::MediaTek},
        {"LITE-ON","IHBS112",Family::MediaTek},{"PLDS","DH-16",Family::MediaTek},
        {"HL-DT-ST","DVDRAM  GP65",Family::Panasonic},{"HL-DT-ST","DVDRAM GH24",Family::MediaTek},
        {"TSSTcorp","CDDVDW X",Family::MediaTek},{"ASUS","DRW-24",Family::MediaTek},
        {"_NEC","ND-3500",Family::NEC},{"SONY","DVD RW AD-7240S",Family::NEC},
        {"SONYX","AD-7240S",Family::Unknown},{"OTHER","PX-891SAF PLUS",Family::Unknown}}) {
        Device d;d.vendor=row.vendor;d.model=row.model;
        r=identify(d);
        check(r.ok && r.info.family==row.family && dev.calls==3 && !r.has("D8") && !r.has("Q-Check") &&
              !r.has("Accurate Stream") && !r.has("TLA") && !r.has("quirks") && !r.has("%"),
              std::string("passive identification for ")+row.vendor+" "+row.model);
    }
    Device d;d.vendor="OTHER";d.model="UNKNOWN";d.firmware="NEXT";d.extra="FORMATMT";d.bytes=56;d.additional=51;
    r=identify(d);
    check(r.ok && r.info.family==Family::Unknown && r.has("NEXT") && !r.has("MediaTek") && !r.has("NEC"),
          "firmware substrings and vendor-specific bytes do not identify a controller");
    d.extra.clear();d.firmware="MT01";
    check(identify(d).info.family==Family::Unknown,"MT in the revision is insufficient evidence");
    d.firmware.clear();
    check(identify(d).has("No matching controller"),"missing firmware leaves an unknown model unclassified");
}

void ihas124F() {
    // Standard INQUIRY fields at 0x93A0 in the iHAS124 F CL9P capture.
    Device d;
    d.vendor="ATAPI   ";d.model="iHAS124   F     ";d.firmware="CL9P";
    d.additional=0x5b;d.bytes=96;
    auto r=identify(d);
    check(r.ok && r.info.family==Family::MediaTek && r.info.oem=="LiteOn" &&
          r.has("ATAPI iHAS124   F") && r.has("CL9P") && r.has("MediaTek MT1862") &&
          r.has("unverified") && !r.has("No matching controller"),
          "ATAPI iHAS124 F CL9P shows the controller from the model specification");
    check(r.info.usb==Usb::No && r.info.deviceBus=="SATA" && dev.inquiries==1 &&
          dev.properties==2 && dev.calls==3 && !dev.tlaCalls,
          "iHAS identification stays passive and preserves SATA reporting");
    d.model="IHAS124 F";d.firmware="CL99";
    check(identify(d).has("MediaTek MT1862"),"CL99 with a single model space matches the same revision");
    d.vendor="liteon";d.model="DVDRW iHAS124 F";
    check(identify(d).has("MediaTek MT1862"),"LiteOn alias matches the same complete model");
    d.model="iHAS124 B";
    r=identify(d);
    check(r.info.family==Family::MediaTek && !r.has("MT1862"),"other LiteOn revisions retain the family estimate only");
    d.vendor="ATAPI";d.firmware="CL9P";
    for (const auto* model:{"iHAS124","iHAS124 B","iHAS124 F2","iHAS1240 F","iHAS324 F","DVD-ROM"}) {
        d.model=model;
        r=identify(d);
        check(r.ok && r.info.family==Family::Unknown && !r.has("MT1862"),
              std::string("ATAPI and CL9P alone cannot identify ")+model);
    }
    // The product field is 16 bytes. A conflicting device type must not
    // disappear before matching the controller, even for a LiteOn vendor.
    for (const auto* vendor:{"ATAPI","LITE-ON","LITEON"}) {
        d.vendor=vendor;
        for (const auto* prefix:{"","DVDR ","DVDRW ","DVD RW ","DVD-RW "}) {
            d.model=std::string(prefix)+"iHAS124 F";
            r=identify(d);
            check(r.ok && r.info.family==Family::MediaTek && r.info.controllerModel=="MT1862" &&
                  r.has("MediaTek MT1862") && dev.calls==3,
                  "DVD writer identity accepted for "+d.vendor+" "+d.model);
        }
        for (const auto* prefix:{"CD-R ","CD-RW ","CD-ROM ","BD-RW ","BD-ROM "}) {
            d.model=std::string(prefix)+"iHAS124 F";
            r=identify(d);
            check(r.ok && r.info.family==Family::Unknown && r.info.controllerModel.empty() &&
                  r.info.oem.empty() && !r.has("MT1862") && dev.calls==3,
                  "reject conflicting drive type for "+d.vendor+" "+d.model);
        }
    }
    d.model="iHAS124   F";d.vendor="OTHER";
    check(identify(d).info.family==Family::Unknown,"unrelated vendors cannot borrow the iHAS124 F rule");
    d.vendor="ATAPI";d.adapter=BusTypeVirtual;
    r=identify(d);
    check(r.info.virtualDrive && r.info.family==Family::Unknown && !r.has("MT1862"),
          "a virtual iHAS124 F never inherits a physical controller estimate");
}

void inquiry() {
    for (DWORD n : {0UL,5UL,16UL,35UL,97UL}) {
        Device d;d.bytes=n;
        check(identify(d).cleanFailure() && dev.calls==1,"invalid INQUIRY transfer "+std::to_string(n));
    }
    for (BYTE type : {BYTE(0),BYTE(0x25),BYTE(0x7f)}) {
        Device d;d.peripheral=type;
        check(identify(d).cleanFailure() && !dev.properties,"invalid optical peripheral "+std::to_string(type));
    }
    Device d;d.additional=30;
    check(identify(d).cleanFailure(),"declared length must include all identity fields");
    d.additional=51;
    check(identify(d).cleanFailure(),"a transfer shorter than the declared and requested data is incomplete");
    d.bytes=96;d.additional=120;
    check(identify(d).ok,"a full allocation is sufficient when the drive offers further data");
    d={};d.model="";
    check(identify(d).cleanFailure(),"blank model cannot classify a drive");
    d={};d.model[5]=0;
    check(identify(d).cleanFailure(),"embedded NUL cannot truncate a model into a match");
    d={};d.vendor[3]='\n';
    check(identify(d).cleanFailure(),"multiline vendor is rejected");
    d={};d.firmware[0]='\xff';
    check(identify(d).cleanFailure(),"nonprintable revision is rejected");
    d={};d.ok=false;
    check(identify(d).cleanFailure(),"transport failure ignores valid-looking residual data");
    d.sense={0x70,6,0x28,0,true,{}};
    check(identify(d).cleanFailure() && !dev.properties,"medium change prevents any follow-up request");
    d={};d.sense={0x71,1,0x17,0,true,{}};
    check(identify(d).cleanFailure(),"deferred error cannot authenticate a fresh reply");
    d.sense={0x70,1,0,0,false,{}};
    check(identify(d).cleanFailure(),"incomplete sense cannot supply evidence");
    d.sense={0x72,1,0x17,0,true,{}};
    check(identify(d).ok,"a complete current recovered response can carry identity");
    check(identify({},true).cleanFailure() && !dev.calls,"pre-existing cancellation sends no commands");
    for (auto event : {Change::Cancel,Change::Reopen,Change::Close}) {
        for (int step=1;step<=3;++step) {
            d={};d.interruptAt=step;d.change=event;
            const char* label=event==Change::Cancel ? "cancel" : event==Change::Reopen ? "reopen" : "close";
            check(identify(d).cleanFailure() && dev.calls==step,
                  std::string(label)+" at operation "+std::to_string(step)+" stops all further requests");
        }
    }
}

void buses() {
    for (auto [bus,name] : std::initializer_list<std::pair<STORAGE_BUS_TYPE,const char*>>{
        {BusTypeAta,"ATA"},{BusTypeSata,"SATA"},{BusTypeAtapi,"ATAPI"},{BusTypeScsi,"SCSI"},
        {BusTypeRAID,"RAID"},{BusTypeSas,"SAS"},{BusTypeiScsi,"iSCSI"},{BusType1394,"IEEE 1394"},
        {BusTypeVirtual,"Virtual"},{BusTypeFileBackedVirtual,"File-backed virtual"}}) {
        Device d;d.bus=d.adapter=bus;
        const auto r=identify(d);
        check(r.ok && r.info.deviceBus==name && r.has(name) &&
              ((bus!=BusTypeVirtual && bus!=BusTypeFileBackedVirtual) ||
               (r.info.family==Family::Unknown && r.info.usb==Usb::Unknown && r.has("virtual drive"))),
              std::string("Windows bus type retained for ")+name);
    }
    Device d;d.bus=d.adapter=BusTypeUsb;
    for (const char* name : {"PLEXTOR","JMicron","ASMT","Realtek","VIA"}) {
        d.descriptorVendor=name;d.descriptorProduct="1153";
        auto r=identify(d);
        check(r.info.usb==Usb::Yes && r.has("USB bridge model   Unknown") &&
              !r.has("generic USB bridge") && !r.has("JMS578") && !r.has("ASM1153") &&
              !r.has("VL716") && !r.has("RTL9210") && !r.has("quirks"),
              std::string("device vendor does not prove a USB bridge or audio fault: ")+name);
    }
    d.adapter=BusTypeSata;
    auto r=identify(d);
    check(r.info.usb==Usb::Conflicting && r.has("USB") && r.has("SATA") && r.has("conflicting"),
          "conflicting layers are visible and no cable type is asserted");
    d.adapterBytes=0;
    check(identify(d).info.usb==Usb::Yes,"device bus survives adapter query failure");
    d.deviceBytes=0;
    r=identify(d);
    check(r.ok && r.info.usb==Usb::Unknown && r.has("Device bus         Unknown") &&
          r.has("USB attachment     Unknown"),"failed queries do not yield a definite no");
    d={};d.deviceBytes=0;
    check(identify(d).info.usb==Usb::No,"valid SATA adapter is a fallback for absent device information");
    d.adapterBytes=8;
    check(identify(d).info.usb==Usb::Unknown,"short adapter descriptor cannot assert SATA");
    d.adapterBytes=128;d.adapterSize=8;
    check(identify(d).info.usb==Usb::Unknown,"adapter declared size bounds the usable fields");
    d={};d.bus=d.adapter=BusTypeUnknown;
    check(identify(d).info.usb==Usb::Unknown,"unknown bus is indeterminate");
    d.bus=BusTypeUsb;d.deviceSize=200;
    check(identify(d).info.usb==Usb::Unknown,"truncated device descriptor is ignored");
    d.deviceSize=4;
    check(identify(d).info.usb==Usb::Unknown,"invalid device size cannot identify the bus");
}

void names() {
    BYTE bytes[128]{};
    STORAGE_DEVICE_DESCRIPTOR d{};
    d.Version=sizeof(d);d.Size=sizeof(bytes);d.VendorIdOffset=64;d.ProductIdOffset=80;
    std::memcpy(bytes+64,"PLEXTOR ",8);
    std::memcpy(bytes+80,"PX-891SAF PLUS",14);
    auto name=[&](DWORD got=128){
        deviceData(bytes,d);
        return StorageDescriptor::DeviceName(bytes,got);
    };
    check(name()=="PLEXTOR PX-891SAF PLUS","valid picker strings retain the actual vendor and product");
    check(name(0).empty() && name(8).empty() && name(129).empty(),"invalid returned lengths cannot expose text");
    d.Size=60;
    check(name().empty(),"string offsets past the declared descriptor are rejected");
    d.Size=128;d.ProductIdOffset=0;d.VendorIdOffset=4;
    check(name().empty(),"offsets inside the fixed header are rejected");
    d.VendorIdOffset=64;d.RawPropertiesLength=0xffffffff;
    check(name().empty(),"impossible raw property length is bounded");
    d.RawPropertiesLength=0;d.VendorIdOffset=125;
    std::memcpy(bytes+125,"VIA",3);
    check(name().empty(),"a trailing unterminated field is rejected");
    d.VendorIdOffset=64;bytes[66]='\n';
    check(name().empty(),"picker labels cannot contain line breaks");
}

void revision() {
    auto read=[](Device input) {
        dev=std::move(input);
        dev.allowTla=true;
        ScsiDrive drive;
        drive.Open(L'X');
        std::string value="stale";
        const bool ok=drive.GetPlextorTLA(value);
        if (!ok && !value.empty()) throw std::runtime_error("stale revision retained");
        g_interrupt.SetInterrupted(false);
        return value;
    };
    Device d;d.model="DVDR PX-760A";
    check(read(d).empty() && !dev.calls,"TLA needs separate verified support");
    d.qcheck=true;
    check(read(d)=="0301" && dev.tlaCalls==1,"explicit TLA read accepts four digits with full padding");
    d.tlaBytes=2;d.tla="AB";
    check(read(d).empty() && dev.tlaCalls==1,"two bytes cannot be displayed as a hardware revision");
    d.tlaBytes=16;d.tla="12XY";
    check(read(d).empty(),"a printable run alone cannot validate a revision");
    d.tla="0301x";
    check(read(d).empty(),"revision padding is checked");
    d.tla="0301";d.change=Change::Reopen;d.interruptAt=4;
    check(read(d).empty(),"an explicit EEPROM response cannot cross drive sessions");
    d.model="PX-891SAF PLUS";
    check(read(d).empty() && !dev.tlaCalls,"a Plextor-branded OEM does not receive the EEPROM request");
}
} // namespace

int main() {
    picker();
    models();
    ihas124F();
    inquiry();
    buses();
    names();
    revision();
    return failures ? 1 : 0;
}
