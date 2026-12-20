#pragma once
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <string>

// Both the drive picker and chipset report consume Windows storage properties.
// Only the device name uses the string fields. They do not identify a bridge.
namespace StorageDescriptor {
DWORD Query(HANDLE drive, STORAGE_PROPERTY_ID property, std::span<BYTE> buffer);

template<class Descriptor>
std::optional<Descriptor> Parse(std::span<const BYTE> bytes, DWORD returned) {
    constexpr size_t required = offsetof(Descriptor,BusType) + sizeof(Descriptor::BusType);
    if (returned < required || returned > bytes.size()) return {};
    Descriptor value{};
    std::memcpy(&value, bytes.data(), (std::min)(size_t(returned), sizeof(value)));
    if (value.Version < required || value.Size < value.Version || value.Size > returned) return {};
    return value;
}

inline std::string DeviceName(std::span<const BYTE> bytes, DWORD returned) {
    const auto d = Parse<STORAGE_DEVICE_DESCRIPTOR>(bytes, returned);
    constexpr size_t header = offsetof(STORAGE_DEVICE_DESCRIPTOR,RawDeviceProperties);
    if (!d || d->Version < header || d->RawPropertiesLength > d->Size-header) return {};
    const size_t first = header + d->RawPropertiesLength;
    auto field = [&](DWORD offset) -> std::string {
        if (offset < first || offset >= d->Size) return {};
        const auto* start = reinterpret_cast<const char*>(bytes.data()+offset);
        const size_t limit = d->Size-offset;
        const size_t n = strnlen_s(start,limit);
        if (n == limit) return {};
        std::string result(start,n);
        for (unsigned char c : result) if (c < 32 || c > 126) return {};
        while (!result.empty() && result.back()==' ') result.pop_back();
        return result;
    };
    const auto vendor = field(d->VendorIdOffset);
    const auto model = field(d->ProductIdOffset);
    return vendor.empty() ? model : model.empty() ? vendor : vendor+" "+model;
}
} // namespace StorageDescriptor
