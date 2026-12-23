#define NOMINMAX
#include "OpticalDrive.h"
#include "ConsoleColors.h"
#include "Drive.h"
#include "WriteDiscInternal.h"
#include "WorkflowChecks.h"
#include "ImapiCancelMonitor.h"
#include <comdef.h>
#include <imapi2.h>
#include <imapi2error.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>
#include <windows.h>
#include <wrl/client.h>
#include <iomanip>
#include <ocidl.h>
#include <new>

#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;

// ============================================================================
// Progress sink: receives DDiscFormat2RawCDEvents::Update notifications during
// the synchronous WriteMedia call and renders a live console progress line.
// IMAPI invokes the single dispinterface method (Update) through IDispatch, so
// only IUnknown + IDispatch need real implementations; the work happens in
// Invoke(), which unpacks the IDiscFormat2RawCDEventArgs progress object.
// ============================================================================
class RawCDProgressSink : public DDiscFormat2RawCDEvents {
public:
	RawCDProgressSink() : m_ref(1), m_ftm(nullptr) {
		// Aggregate the free-threaded marshaler so this raw C++ sink is
		// apartment-agile. Without it, a sink advised from an MTA thread can't
		// be marshaled back (no type info), so IMAPI never delivers Update and
		// the burn appears to hang silently.
		const HRESULT marshalHr =
			CoCreateFreeThreadedMarshaler(static_cast<IDispatch*>(this), &m_ftm);
		if (FAILED(marshalHr)) m_ftm = nullptr;
	}
	virtual ~RawCDProgressSink() { if (m_ftm) m_ftm->Release(); }

	// IUnknown
	STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
		if (!ppv) return E_POINTER;
		if (riid == IID_IUnknown || riid == IID_IDispatch ||
			riid == __uuidof(DDiscFormat2RawCDEvents)) {
			*ppv = static_cast<DDiscFormat2RawCDEvents*>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		if (riid == IID_IMarshal && m_ftm) {
			return m_ftm->QueryInterface(riid, ppv);
		}
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() override {
		return static_cast<ULONG>(InterlockedIncrement(&m_ref));
	}
	STDMETHODIMP_(ULONG) Release() override {
		ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
		if (r == 0) delete this;
		return r;
	}

	// IDispatch (minimal: the event arrives via Invoke)
	STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) override {
		if (pctinfo) *pctinfo = 0;
		return S_OK;
	}
	STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo** ppTI) override {
		if (ppTI) *ppTI = nullptr;
		return E_NOTIMPL;
	}
	STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override {
		return E_NOTIMPL;
	}
	STDMETHODIMP Invoke(DISPID, REFIID, LCID, WORD,
		DISPPARAMS* params, VARIANT*, EXCEPINFO*, UINT*) override {
		// Update(IDispatch* sender, IDispatch* progress); dispatch args arrive in
		// reverse order, so the progress object is the first entry in rgvarg.
		if (params && params->cArgs >= 1) {
			VARIANTARG& v = params->rgvarg[0];
			IDispatch* progress =
				(v.vt == VT_DISPATCH) ? v.pdispVal :
				(v.vt == (VT_DISPATCH | VT_BYREF) && v.ppdispVal) ? *v.ppdispVal :
				nullptr;
			if (progress) Report(progress);
		}
		return S_OK;
	}

	// DDiscFormat2RawCDEvents::Update -- in this SDK the dispinterface method is
	// also exposed as a vtable entry, so it must be overridden or the class is
	// abstract. IMAPI may deliver the notification through here or via Invoke;
	// both route to Report().
	STDMETHODIMP Update(IDispatch* /*object*/, IDispatch* progress) override {
		if (progress) Report(progress);
		return S_OK;
	}

private:
	void Report(IDispatch* progress) {
		ComPtr<IDiscFormat2RawCDEventArgs> args;
		if (FAILED(progress->QueryInterface(IID_PPV_ARGS(&args)))) {
			// Callback fired but typed args weren't available -- at least show
			// the burn is alive.
			std::cout << "." << std::flush;
			return;
		}

		// IDiscFormat2RawCDEventArgs inherits IWriteEngine2EventArgs, so the
		// sector getters are callable directly on it.
		LONG startLba = 0, sectorCount = 0, lastWritten = 0;
		LONG elapsed = 0, remaining = 0;
		args->get_StartLba(&startLba);
		args->get_SectorCount(&sectorCount);
		args->get_LastWrittenLba(&lastWritten);
		args->get_ElapsedTime(&elapsed);
		args->get_RemainingTime(&remaining);

		int pct = 0;
		bool finishing = false;
		if (sectorCount > 0) {
			long written = lastWritten - startLba + 1;  // +1: LBAs are 0-based
			if (written < 0) written = 0;
			if (written >= sectorCount) { pct = 100; finishing = true; }
			else pct = static_cast<int>(static_cast<long long>(written) * 100 / sectorCount);
		}

		if (finishing) {
			std::cout << "\r  Burning: 100%  finalizing (writing lead-out, please wait)...   "
				<< std::flush;
		}
		else {
			std::cout << "\r  Burning: " << std::setw(3) << pct << "%"
				<< "  elapsed " << elapsed << "s, remaining " << remaining << "s   "
				<< std::flush;
		}
	}

	volatile LONG m_ref;
	IUnknown* m_ftm;  // free-threaded marshaler (keeps the sink apartment-agile)
};

// ============================================================================
// Helper: Find IMAPI recorder matching a drive letter
// ============================================================================
static bool FindRecorderForDrive(wchar_t driveLetter,
	ComPtr<IDiscRecorder2>& recorder) {

	ComPtr<IDiscMaster2> master;
	HRESULT hr = CoCreateInstance(__uuidof(MsftDiscMaster2), nullptr,
		CLSCTX_ALL, IID_PPV_ARGS(&master));
	if (FAILED(hr)) return false;

	LONG count = 0;
	master->get_Count(&count);

	for (LONG i = 0; i < count; i++) {
		BSTR uid = nullptr;
		if (FAILED(master->get_Item(i, &uid))) continue;

		ComPtr<IDiscRecorder2> rec;
		hr = CoCreateInstance(__uuidof(MsftDiscRecorder2), nullptr,
			CLSCTX_ALL, IID_PPV_ARGS(&rec));
		if (FAILED(hr)) { SysFreeString(uid); continue; }

		hr = rec->InitializeDiscRecorder(uid);
		SysFreeString(uid);
		if (FAILED(hr)) continue;

		SAFEARRAY* mountPoints = nullptr;
		if (SUCCEEDED(rec->get_VolumePathNames(&mountPoints)) && mountPoints) {
			LONG lb = 0, ub = 0;
			SafeArrayGetLBound(mountPoints, 1, &lb);
			SafeArrayGetUBound(mountPoints, 1, &ub);

			// IDiscRecorder2::get_VolumePathNames returns a SAFEARRAY of VARIANT
			// (VT_BSTR elements), not raw BSTRs. Reading an element directly into
			// a BSTR copies the VARIANT header instead of the string pointer --
			// the vt field (VT_BSTR == 8) then looks like the address 0x8 and
			// faults on dereference. Detect the element type and unwrap correctly.
			VARTYPE elemType = VT_EMPTY;
			SafeArrayGetVartype(mountPoints, &elemType);

			for (LONG j = lb; j <= ub; j++) {
				bool matched = false;

				if (elemType == VT_BSTR) {
					BSTR path = nullptr;
					if (SUCCEEDED(SafeArrayGetElement(mountPoints, &j, &path)) && path) {
						matched = (SysStringLen(path) > 0 &&
							towupper(path[0]) == towupper(driveLetter));
						SysFreeString(path);
					}
				}
				else {
					VARIANT v;
					VariantInit(&v);
					if (SUCCEEDED(SafeArrayGetElement(mountPoints, &j, &v))) {
						if (v.vt == VT_BSTR && v.bstrVal && v.bstrVal[0] != L'\0') {
							matched = (towupper(v.bstrVal[0]) == towupper(driveLetter));
						}
						VariantClear(&v);
					}
				}

				if (matched) {
					SafeArrayDestroy(mountPoints);
					recorder = rec;
					return true;
				}
			}
			SafeArrayDestroy(mountPoints);
		}
	}
	return false;
}

// ============================================================================
// Read-only IStream view over a bounded file range. Each track gets its own
// file-backed stream, so IMAPI can keep every stream alive without retaining
// the entire disc image in HGLOBAL memory.
// ============================================================================
class FileRangeStream final : public IStream {
public:
	FileRangeStream(std::wstring path, ULONGLONG offset, ULONGLONG length,
        std::shared_ptr<const BurnFidelity::Image> raw = {})
        : m_path(std::move(path)), m_offset(offset), m_length(length), m_raw(std::move(raw)) {}
	~FileRangeStream() { if (m_file != INVALID_HANDLE_VALUE) CloseHandle(m_file); }

	HRESULT Open() {
		m_file = CreateFileW(m_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
		if (m_file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER size{};
        if (m_raw && (!GetFileSizeEx(m_file, &size) ||
            size.QuadPart != LONGLONG(m_raw->sectors) * AUDIO_SECTOR_SIZE)) return STG_E_READFAULT;
        return S_OK;
	}

	STDMETHODIMP QueryInterface(REFIID iid, void** value) override {
		if (!value) return E_POINTER;
		*value = nullptr;
		if (iid == IID_IUnknown || iid == IID_ISequentialStream || iid == IID_IStream)
			*value = static_cast<IStream*>(this);
		if (!*value) return E_NOINTERFACE;
		AddRef();
		return S_OK;
	}
	STDMETHODIMP_(ULONG) AddRef() override {
		return static_cast<ULONG>(InterlockedIncrement(&m_ref));
	}
	STDMETHODIMP_(ULONG) Release() override {
		const ULONG refs = static_cast<ULONG>(InterlockedDecrement(&m_ref));
		if (refs == 0) delete this;
		return refs;
	}
	STDMETHODIMP Read(void* data, ULONG bytes, ULONG* read) override {
		if (read) *read = 0;
        if (g_interrupt.IsInterrupted()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
		if (!data && bytes != 0) return STG_E_INVALIDPOINTER;
		if (bytes == 0) return S_OK;
        if (m_position >= m_length) return m_raw ? S_FALSE : S_OK;
		const DWORD request = static_cast<DWORD>((std::min)(
			static_cast<ULONGLONG>(bytes), m_length - m_position));
		if (m_raw) {
            const auto audio = [this](DWORD sector, DWORD, BYTE* out) {
                if (sector < m_first || sector - m_first >= m_count) {
                    LARGE_INTEGER start{};
                    start.QuadPart = LONGLONG(sector) * AUDIO_SECTOR_SIZE;
                    const auto count = (std::min)(DWORD(64), m_raw->sectors - sector);
                    const DWORD bytesToRead = count * AUDIO_SECTOR_SIZE;
                    DWORD actual = 0;
                    if (!SetFilePointerEx(m_file, start, nullptr, FILE_BEGIN) ||
                        !ReadFile(m_file, m_cache.data(), bytesToRead, &actual, nullptr) ||
                        actual != bytesToRead) return false;
                    m_first = sector;
                    m_count = count;
                }
                memcpy(out, m_cache.data() + (sector - m_first) * AUDIO_SECTOR_SIZE, AUDIO_SECTOR_SIZE);
                return true;
            };
            if (!BurnFidelity::Render(*m_raw, m_position, static_cast<BYTE*>(data), request, audio))
                return STG_E_READFAULT;
            m_position += request;
            if (read) *read = request;
            return request == bytes ? S_OK : S_FALSE;
        }
        LARGE_INTEGER absolute{};
		absolute.QuadPart = static_cast<LONGLONG>(m_offset + m_position);
		if (!SetFilePointerEx(m_file, absolute, nullptr, FILE_BEGIN))
			return HRESULT_FROM_WIN32(GetLastError());
		DWORD got = 0;
		if (!ReadFile(m_file, data, request, &got, nullptr))
			return HRESULT_FROM_WIN32(GetLastError());
		m_position += got;
		if (read) *read = got;
		return got == request ? S_OK : S_FALSE;
	}
	STDMETHODIMP Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
	STDMETHODIMP Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* result) override {
		LONGLONG base = 0;
		if (origin == STREAM_SEEK_CUR) base = static_cast<LONGLONG>(m_position);
		else if (origin == STREAM_SEEK_END) base = static_cast<LONGLONG>(m_length);
		else if (origin != STREAM_SEEK_SET) return STG_E_INVALIDFUNCTION;
		if (move.QuadPart > (std::numeric_limits<LONGLONG>::max)() - base) return STG_E_INVALIDFUNCTION;
        const LONGLONG next = base + move.QuadPart;
		if (next < 0 || static_cast<ULONGLONG>(next) > m_length)
			return STG_E_INVALIDFUNCTION;
		m_position = static_cast<ULONGLONG>(next);
		if (result) result->QuadPart = m_position;
		return S_OK;
	}
	STDMETHODIMP SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
	STDMETHODIMP CopyTo(IStream* target, ULARGE_INTEGER count,
		ULARGE_INTEGER* readTotal, ULARGE_INTEGER* writtenTotal) override {
		if (!target) return STG_E_INVALIDPOINTER;
		if (readTotal) readTotal->QuadPart = 0;
		if (writtenTotal) writtenTotal->QuadPart = 0;
		std::vector<BYTE> buffer(64 * 1024);
		ULONGLONG remaining = count.QuadPart;
		while (remaining > 0) {
			ULONG got = 0;
			const ULONG request = static_cast<ULONG>((std::min)(remaining,
				static_cast<ULONGLONG>(buffer.size())));
			HRESULT hr = Read(buffer.data(), request, &got);
			if (FAILED(hr)) return hr;
			if (got == 0) break;
			ULONG written = 0;
			hr = target->Write(buffer.data(), got, &written);
			if (FAILED(hr) || written != got) return STG_E_WRITEFAULT;
			if (readTotal) readTotal->QuadPart += got;
			if (writtenTotal) writtenTotal->QuadPart += written;
			remaining -= got;
		}
		return remaining == 0 ? S_OK : S_FALSE;
	}
	STDMETHODIMP Commit(DWORD) override { return S_OK; }
	STDMETHODIMP Revert() override { return STG_E_REVERTED; }
	STDMETHODIMP LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
	STDMETHODIMP UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
	STDMETHODIMP Stat(STATSTG* stat, DWORD) override {
		if (!stat) return STG_E_INVALIDPOINTER;
		ZeroMemory(stat, sizeof(*stat));
		stat->type = STGTY_STREAM;
		stat->cbSize.QuadPart = m_length;
		stat->grfMode = STGM_READ;
		return S_OK;
	}
	STDMETHODIMP Clone(IStream** stream) override {
		if (!stream) return E_POINTER;
		*stream = nullptr;
		auto* clone = new (std::nothrow) FileRangeStream(m_path, m_offset, m_length, m_raw);
		if (!clone) return E_OUTOFMEMORY;
		HRESULT hr = clone->Open();
		if (SUCCEEDED(hr)) {
			clone->m_position = m_position;
			*stream = clone;
		}
		else clone->Release();
		return hr;
	}

private:
	volatile LONG m_ref = 1;
	std::wstring m_path;
	HANDLE m_file = INVALID_HANDLE_VALUE;
	ULONGLONG m_offset = 0;
	ULONGLONG m_length = 0;
	ULONGLONG m_position = 0;
    std::shared_ptr<const BurnFidelity::Image> m_raw;
    DWORD m_first = 0, m_count = 0;
    std::vector<BYTE> m_cache = std::vector<BYTE>(m_raw ? 64 * AUDIO_SECTOR_SIZE : 0);
};

// A raw image needs the recorder's explicit RAW sector type, not just a
// successful MODE SELECT or the ability to read subchannel data.
static bool OffersRaw96(IDiscFormat2RawCD* writer) {
    SAFEARRAY* types = nullptr;
    if (FAILED(writer->get_SupportedSectorTypes(&types)) || !types) return false;
    LONG lo = 0, hi = -1;
    VARTYPE type = VT_EMPTY;
    bool found = false;
    if (SafeArrayGetDim(types) == 1 && SUCCEEDED(SafeArrayGetVartype(types, &type)) &&
        SUCCEEDED(SafeArrayGetLBound(types, 1, &lo)) && SUCCEEDED(SafeArrayGetUBound(types, 1, &hi))) {
        for (LONG i = lo; i <= hi && !found; ++i) {
            if (type == VT_VARIANT) {
                VARIANT v{};
                if (SUCCEEDED(SafeArrayGetElement(types, &i, &v)))
                    found = (v.vt == VT_UI4 || v.vt == VT_I4) && v.ulVal == IMAPI_FORMAT2_RAW_CD_SUBCODE_IS_RAW;
                VariantClear(&v);
            } else if (type == VT_UI4 || type == VT_I4) {
                ULONG v = 0;
                found = SUCCEEDED(SafeArrayGetElement(types, &i, &v)) && v == IMAPI_FORMAT2_RAW_CD_SUBCODE_IS_RAW;
            }
        }
    }
    SafeArrayDestroy(types);
    return found;
}

static BurnFidelity::Result WriteRawImage(wchar_t letter, const std::wstring& bin,
    const std::shared_ptr<BurnFidelity::Image>& image, int speed) {
    using namespace BurnFidelity;
    ComPtr<IDiscRecorder2> recorder;
    ComPtr<IDiscFormat2RawCD> writer;
    if (!FindRecorderForDrive(letter, recorder) ||
        FAILED(CoCreateInstance(__uuidof(MsftDiscFormat2RawCD), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&writer))))
        return Result::Unavailable;
    VARIANT_BOOL supported = VARIANT_FALSE;
    Capability caps;
    caps.recorder = SUCCEEDED(writer->IsRecorderSupported(recorder.Get(), &supported)) && supported == VARIANT_TRUE;
    if (!caps.recorder || FAILED(writer->put_Recorder(recorder.Get()))) return Result::Unavailable;
    supported = VARIANT_FALSE;
    caps.media = SUCCEEDED(writer->IsCurrentMediaSupported(recorder.Get(), &supported)) && supported == VARIANT_TRUE;
    caps.raw96 = OffersRaw96(writer.Get());
    if (!caps.media || !caps.raw96) return Result::Unavailable;
    BSTR client = SysAllocString(L"OptiScan");
    if (!client) return Result::Failed;
    HRESULT hr = writer->put_ClientName(client);
    SysFreeString(client);
    if (FAILED(hr)) return Result::Unavailable;

    ComPtr<IStream> stream;
    auto* file = new (std::nothrow) FileRangeStream(bin, 0, image->Bytes(), image);
    if (!file) return Result::Failed;
    stream.Attach(file);
    if (FAILED(file->Open())) {
        Console::Error("The BIN is missing or changed size. Write cancelled.\n");
        return Result::Failed;
    }
    if (WorkflowChecks::SimulationRequested() || g_interrupt.IsInterrupted()) return Result::Failed;
    if (FAILED(writer->PrepareMedia())) return Result::Unavailable;
    ImapiMediaSession<IDiscFormat2RawCD> media(writer.Get());
    LONG limit = 0;
    IMAPI_FORMAT2_RAW_CD_DATA_SECTOR_TYPE actual{};
    caps.confirmed = SUCCEEDED(writer->put_RequestedSectorType(IMAPI_FORMAT2_RAW_CD_SUBCODE_IS_RAW)) &&
        SUCCEEDED(writer->get_RequestedSectorType(&actual)) && actual == IMAPI_FORMAT2_RAW_CD_SUBCODE_IS_RAW &&
        SUCCEEDED(writer->get_LastPossibleStartOfLeadout(&limit)) && limit >= LONG(image->sectors);
    const bool prepared = caps.CanPrepare(WorkflowChecks::SimulationRequested(), image->CanWriteRaw());
    auto result = Submit(prepared, g_interrupt.IsInterrupted(), [&] {
        if (speed > 0 && FAILED(writer->SetWriteSpeed(speed * 75, VARIANT_FALSE)))
            Console::Warning("Raw writer could not set the requested speed.\n");
        ImapiCancelMonitor cancel(writer.Get(), true);
        if (!cancel.Ready() || g_interrupt.IsInterrupted() || WorkflowChecks::SimulationRequested()) return false;
        ComPtr<IConnectionPointContainer> container;
        ComPtr<IConnectionPoint> connection;
        DWORD cookie = 0;
        auto* sink = new RawCDProgressSink();
        if (SUCCEEDED(writer.As(&container)) &&
            SUCCEEDED(container->FindConnectionPoint(__uuidof(DDiscFormat2RawCDEvents), &connection)))
            connection->Advise(sink, &cookie);
        Console::Info(image->mode == BurnMode::Playback
            ? "Writing raw P-W (DAO-96, playback compatibility)"
            : image->mode == BurnMode::RawAsSaved
                ? "Writing raw P-W as saved (DAO-96, unverified)"
                : "Writing raw P-W (DAO-96, archival preservation)");
        if (image->repaired) std::cout << " | Q repairs: " << image->repaired;
        std::cout << '\n';
        hr = g_interrupt.IsInterrupted() || WorkflowChecks::SimulationRequested()
            ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : writer->WriteMedia(stream.Get());
        if (connection && cookie) connection->Unadvise(cookie);
        sink->Release();
        std::cout << '\n';
        if (FAILED(hr)) {
            Console::Error("Raw write failed (HRESULT 0x");
            std::cout << std::hex << hr << std::dec << "). No retry on this disc.\n";
        }
        return SUCCEEDED(hr);
    });
    const bool released = SUCCEEDED(media.Release());
    if (!released) Console::Error("Could not release the raw recording session.\n");
    return AfterMediaRelease(result, released);
}

BurnFidelity::Result WriteDiscInternal::TryRawPW(ScsiDrive& drive, const std::wstring& bin,
    const std::shared_ptr<BurnFidelity::Image>& image, int speed, bool simulate) {
    using namespace BurnFidelity;
    const auto letter = drive.GetDriveLetter();
    if (!letter || simulate || WorkflowChecks::SimulationRequested() || !image->CanWriteRaw())
        return Result::Unavailable;
    if (g_interrupt.IsInterrupted()) return Result::Failed;
    const auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return Result::Unavailable;
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    drive.Close();
    const auto status = WriteRawImage(letter, bin, image, speed);
    // All recorder references and the exclusive IMAPI session have gone out of scope.
    const bool reopened = drive.Open(letter);
    if (!reopened && status != Result::Written && status != Result::FinalizationUnconfirmed)
        Console::Error("Cannot reopen selected recorder after raw mode check.\n");
    return AfterRecorderReopen(status, reopened, g_interrupt.IsInterrupted());
}

static HRESULT CreateStreamFromFileRange(const std::wstring& filePath,
	long long offset, DWORD length, IStream** ppStream) {
	if (!ppStream) return E_POINTER;
	*ppStream = nullptr;
	if (offset < 0) return E_INVALIDARG;
	auto* range = new (std::nothrow) FileRangeStream(filePath,
		static_cast<ULONGLONG>(offset), length);
	if (!range) return E_OUTOFMEMORY;
	HRESULT hr = range->Open();
	if (SUCCEEDED(hr)) *ppStream = range;
	else range->Release();
	return hr;
}

// ============================================================================
// WriteDiscIMAPI - IMAPI2 fallback when raw SCSI CUE SHEET is rejected
// ============================================================================
BurnFidelity::Result OpticalDrive::WriteDiscIMAPI(const std::wstring& binFile,
	const std::vector<TrackWriteInfo>& tracks,
	DWORD totalSectors, int speed) {
    using BurnFidelity::Result;

    if (g_interrupt.IsInterrupted() || WorkflowChecks::SimulationRequested()) {
        Console::Warning("IMAPI write not started: cancelled or simulation requested.\n");
        return Result::Failed;
    }
	Console::BoxHeading("IMAPI2 Fallback Write");
	Console::Info("Using Microsoft IMAPI2 API (drive rejected raw SCSI layout)\n");

    // Both DAO and TAO must consume the complete audio range exactly once.
    DWORD next = 0;
    for (const auto& track : tracks) {
        if (!track.isAudio || track.startLBA != next || track.endLBA < next ||
            track.endLBA >= totalSectors) {
            Console::Error("Incomplete or overlapping IMAPI audio ranges.\n");
            return Result::Failed;
        }
        next = track.endLBA + 1;
    }
    if (!next || next != totalSectors) return Result::Failed;

	// ── Resolve drive letter from m_drive before closing it ─────────
	// The selected letter is remembered by ScsiDrive::Open. Re-discovering it
	// by vendor/model can target the first of two identical drives and burn the
	// wrong recorder.
	wchar_t driveLetter = m_drive.GetDriveLetter();

	if (driveLetter == L'\0') {
		Console::Error("Cannot identify drive letter for IMAPI2\n");
		return Result::Failed;
	}

	PrintDriveIdentity(driveLetter);

	// Close SCSI handle so IMAPI2 can get exclusive access
	m_drive.Close();

	// Initialize COM
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	bool comOwner = SUCCEEDED(hr);
    // Cancellation control is marshaled to an MTA helper. The GUI worker is
    // an MTA; do not block a pre-existing STA caller during that handoff.
	if (FAILED(hr)) {
		Console::Error("COM initialization failed\n");
		m_drive.Open(driveLetter);
		return Result::Failed;
	}

    struct ComApartment {
        bool owned;
        ~ComApartment() { if (owned) CoUninitialize(); }
    } apartment{comOwner};
    struct RestoreHandle {
        ScsiDrive& drive;
        wchar_t letter;
        ~RestoreHandle() {
            if (!drive.IsOpen() && !drive.Open(letter))
                Console::Warning("Could not reopen the selected drive after IMAPI2 released it.\n");
        }
    } restoreHandle{m_drive, driveLetter};

	ComPtr<IDiscRecorder2> recorder;
	if (!FindRecorderForDrive(driveLetter, recorder)) {
		Console::Error("IMAPI2 cannot find disc recorder for drive ");
		std::wcout << driveLetter << L":\n";
		return Result::Failed;
	}

	// ── Attempt 1: True DAO via IRawCDImageCreator (proper multi-track TOC) ─
	// The legacy single-stream RawCD approach collapsed the whole disc into
	// one track. IRawCDImageCreator builds a correct multi-track DAO image
	// (lead-in TOC, per-track boundaries, track-1 pregap) and writes it in a
	// single session via IDiscFormat2RawCD -- the path this drive supports.
	Console::Info("Building Disc-At-Once image (IMAPI2 IRawCDImageCreator)...\n");
	{
		// Flip to true only for albums that must play seamlessly. IMAPI cannot
		// reproduce arbitrary per-track pregap lengths from the .bin; standard
		// mode inserts the Red Book 2-second gap, gapless bleeds the last 2s of
		// each track into the next track's pregap.
		const VARIANT_BOOL kGaplessAudio = VARIANT_FALSE;

		ComPtr<IRawCDImageCreator> creator;
		hr = CoCreateInstance(__uuidof(MsftRawCDImageCreator), nullptr,
			CLSCTX_ALL, IID_PPV_ARGS(&creator));

		if (SUCCEEDED(hr) && !tracks.empty()) {
			creator->put_DisableGaplessAudio(kGaplessAudio);
			creator->put_StartingTrackNumber(tracks[0].trackNumber);

			bool addOk = true;
			for (size_t i = 0; i < tracks.size(); i++) {
				const auto& t = tracks[i];
				if (t.endLBA < t.startLBA) { addOk = false; break; }

				DWORD trackSectors = t.endLBA - t.startLBA + 1;
				long long fileOffset = static_cast<long long>(t.startLBA) * AUDIO_SECTOR_SIZE;
				const unsigned long long trackByteCount =
					static_cast<unsigned long long>(trackSectors) * AUDIO_SECTOR_SIZE;
				if (trackByteCount > (std::numeric_limits<DWORD>::max)()) {
					Console::Warning("Track is too large for the IMAPI stream interface\n");
					addOk = false;
					break;
				}
				DWORD trackBytes = static_cast<DWORD>(trackByteCount);

				ComPtr<IStream> trackStream;
				hr = CreateStreamFromFileRange(binFile, fileOffset, trackBytes, &trackStream);
				if (FAILED(hr)) { addOk = false; break; }

				LONG trackIndex = 0;
				hr = creator->AddTrack(IMAPI_CD_SECTOR_AUDIO, trackStream.Get(), &trackIndex);
				if (FAILED(hr)) {
					Console::Warning("AddTrack failed for track ");
					std::cout << t.trackNumber << " (HRESULT: "
						<< std::hex << hr << std::dec << ")\n";
					addOk = false;
					break;
				}
			}

			ComPtr<IStream> image;
			if (addOk && SUCCEEDED(creator->CreateResultImage(&image))) {
				ComPtr<IDiscFormat2RawCD> rawCD;
				hr = CoCreateInstance(__uuidof(MsftDiscFormat2RawCD), nullptr,
					CLSCTX_ALL, IID_PPV_ARGS(&rawCD));

				if (SUCCEEDED(hr)) {
					VARIANT_BOOL supported = VARIANT_FALSE;
					rawCD->IsCurrentMediaSupported(recorder.Get(), &supported);

					if (supported == VARIANT_TRUE &&
						SUCCEEDED(rawCD->put_Recorder(recorder.Get()))) {

						// IMAPI requires a non-empty client name before the media
						// can be prepared, else PrepareMedia fails with
						// E_IMAPI_DF2RAW_CLIENT_NAME_IS_NOT_VALID (0xC0AA0604).
						BSTR clientName = SysAllocString(L"OptiScan");
						rawCD->put_ClientName(clientName);
						SysFreeString(clientName);

						rawCD->put_RequestedSectorType(
							IMAPI_FORMAT2_RAW_CD_SUBCODE_IS_COOKED);
						LONG sectorsPerSecond = static_cast<LONG>(speed) * 75;
						rawCD->SetWriteSpeed(sectorsPerSecond, VARIANT_FALSE);

						hr = rawCD->PrepareMedia();
						if (FAILED(hr)) {
							Console::Warning("IMAPI2 DAO PrepareMedia failed (HRESULT: ");
							std::cout << std::hex << hr << std::dec << ")\n";
						}
						else {
                            ImapiMediaSession<IDiscFormat2RawCD> media(rawCD.Get());
							Console::Info("Writing disc via IMAPI2 DAO (");
							std::cout << tracks.size() << " tracks)...\n";

							// Hook progress notifications so the synchronous
							// WriteMedia call reports a live percentage instead of
							// a silent multi-minute wait.
							DWORD adviseCookie = 0;
							ComPtr<IConnectionPoint> connPoint;
							RawCDProgressSink* sink = new RawCDProgressSink();
							{
								ComPtr<IConnectionPointContainer> cpc;
								HRESULT hrAdvise = rawCD.As(&cpc);
								if (SUCCEEDED(hrAdvise))
									hrAdvise = cpc->FindConnectionPoint(
										__uuidof(DDiscFormat2RawCDEvents), &connPoint);
								if (SUCCEEDED(hrAdvise))
									hrAdvise = connPoint->Advise(sink, &adviseCookie);
								if (FAILED(hrAdvise)) {
									Console::Warning("Progress events unavailable (HRESULT: ");
									std::cout << std::hex << hrAdvise << std::dec
										<< ") - burn runs without a progress readout\n";
								}
							}

							// CreateResultImage() produces an image starting at
							// MSF 95:00:00, which is exactly what WriteMedia expects.
                            {
                                ImapiCancelMonitor cancel(rawCD.Get(), true);
                                if (!cancel.Ready()) Console::Error("Cannot establish IMAPI cancellation control; write not started.\n");
                                hr = cancel.Ready() && !g_interrupt.IsInterrupted()
                                    ? rawCD->WriteMedia(image.Get())
                                    : HRESULT_FROM_WIN32(ERROR_CANCELLED);
                            }

							if (connPoint && adviseCookie)
								connPoint->Unadvise(adviseCookie);
							sink->Release();
							std::cout << "\n";

                            const HRESULT releaseResult = media.Release();
                            if (FAILED(releaseResult)) {
                                Console::Warning("Could not release the DAO recording session.\n");
                                return BurnFidelity::AfterMediaRelease(
                                    SUCCEEDED(hr) ? Result::Written : Result::Failed, false);
                            }

							if (SUCCEEDED(hr)) {
								Console::Success("IMAPI2 DAO write completed\n");
								if constexpr (kGaplessAudio == VARIANT_FALSE) {
									Console::Warning("Inter-track pregaps normalized to 2 seconds (drive limitation)\n");
								}
                                // RestoreHandle reopens only after COM releases its recorder.
                                return Result::Written;
							}
							Console::Warning("IMAPI2 DAO WriteMedia failed (HRESULT: ");
							std::cout << std::hex << hr << std::dec << ")\n";
                            // A failed write may have modified the disc; do not
                            // start another recording strategy on that medium.
                            return Result::Failed;
						}
					}
				}
			}
		}
		Console::Info("DAO image path unavailable - trying TAO...\n");
	}

    if (g_interrupt.IsInterrupted()) return Result::Failed;
	// ── Attempt 2: TAO fallback (functional but adds 2-sec gaps) ────
	Console::Warning("Track-At-Once mode: inter-track gaps will be 2 seconds\n");
	Console::Warning("This will NOT produce a 1:1 copy of the original disc\n");

	ComPtr<IDiscFormat2TrackAtOnce> tao;
	hr = CoCreateInstance(__uuidof(MsftDiscFormat2TrackAtOnce), nullptr,
		CLSCTX_ALL, IID_PPV_ARGS(&tao));
	if (FAILED(hr)) {
		Console::Error("Cannot create IMAPI2 TAO writer (HRESULT: ");
		std::cout << std::hex << hr << std::dec << ")\n";
		return Result::Failed;
	}

	VARIANT_BOOL supported = VARIANT_FALSE;
	hr = tao->IsCurrentMediaSupported(recorder.Get(), &supported);
	if (FAILED(hr) || supported == VARIANT_FALSE) {
		Console::Error("Current media not supported by IMAPI2\n");
		return Result::Failed;
	}

	hr = tao->put_Recorder(recorder.Get());
	if (FAILED(hr)) {
		Console::Error("Cannot assign recorder (HRESULT: ");
		std::cout << std::hex << hr << std::dec << ")\n";
		return Result::Failed;
	}

	// TAO writer also requires a client name before PrepareMedia, else it
	// fails with E_IMAPI_DF2TAO_CLIENT_NAME_IS_NOT_VALID (0xC0AA050F).
	BSTR taoClientName = SysAllocString(L"OptiScan");
	tao->put_ClientName(taoClientName);
	SysFreeString(taoClientName);

	LONG sectorsPerSecond = static_cast<LONG>(speed) * 75;
	tao->SetWriteSpeed(sectorsPerSecond, VARIANT_FALSE);

	hr = tao->PrepareMedia();
	if (FAILED(hr)) {
		Console::Error("IMAPI2 TAO PrepareMedia failed (HRESULT: ");
		std::cout << std::hex << hr << std::dec << ")\n";
		return Result::Failed;
	}

    ImapiMediaSession<IDiscFormat2TrackAtOnce> media(tao.Get());
	Console::Info("Writing ");
	std::cout << tracks.size() << " tracks via IMAPI2 Track-At-Once...\n";

    for (size_t i = 0; i < tracks.size(); i++) {
        if (g_interrupt.IsInterrupted()) {
            media.Release(); return Result::Failed;
        }
		const auto& t = tracks[i];
		if (t.endLBA < t.startLBA) {
			Console::Error("Invalid track range supplied to IMAPI2\n");
			media.Release();
			return Result::Failed;
		}
		DWORD trackSectors = t.endLBA - t.startLBA + 1;
		const unsigned long long trackByteCount =
			static_cast<unsigned long long>(trackSectors) * AUDIO_SECTOR_SIZE;
		if (trackByteCount > (std::numeric_limits<DWORD>::max)()) {
			Console::Error("Track is too large for the IMAPI stream interface\n");
			media.Release();
			return Result::Failed;
		}
		DWORD trackBytes = static_cast<DWORD>(trackByteCount);
		long long fileOffset = static_cast<long long>(t.startLBA) * AUDIO_SECTOR_SIZE;

		Console::Info("  Track ");
		std::cout << t.trackNumber << " (" << trackSectors << " sectors, "
			<< (trackBytes / (1024 * 1024)) << " MB)...\n";

		ComPtr<IStream> stream;
		hr = CreateStreamFromFileRange(binFile, fileOffset, trackBytes, &stream);
		if (FAILED(hr)) {
			Console::Error("Cannot create stream for track ");
			std::cout << t.trackNumber << "\n";
			media.Release();
			return Result::Failed;
		}

        {
            ImapiCancelMonitor cancel(tao.Get(), false);
            if (!cancel.Ready()) Console::Error("Cannot establish IMAPI cancellation control; track not started.\n");
            hr = cancel.Ready() && !g_interrupt.IsInterrupted()
                ? tao->AddAudioTrack(stream.Get()) : HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }
		if (FAILED(hr)) {
			Console::Error("IMAPI2 AddAudioTrack failed for track ");
			std::cout << t.trackNumber << " (HRESULT: "
				<< std::hex << hr << std::dec << ")\n";
			media.Release();
			return Result::Failed;
		}

		Console::Success("  Track ");
		std::cout << t.trackNumber << " written\n";
	}

	hr = media.Release();
	if (FAILED(hr)) {
		Console::Warning("IMAPI2 ReleaseMedia warning (HRESULT: ");
		std::cout << std::hex << hr << std::dec << ")\n";
        return BurnFidelity::AfterMediaRelease(Result::Written, false);
	}
	Console::Success("IMAPI2 TAO write completed successfully\n");
	Console::Warning("Note: inter-track gaps are 2 seconds (not original layout)\n");
    return Result::Written; // RestoreHandle runs after the recorder has been released.
}
