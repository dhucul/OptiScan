#pragma once
#include <windows.h>

// Serializes profile updates across OptiScan processes. Never hold this
// lock while issuing drive commands or waiting for a validation pass.
class DriveProfileLock {
public:
	DriveProfileLock(const DriveProfileLock&) = delete;
	DriveProfileLock& operator=(const DriveProfileLock&) = delete;
	DriveProfileLock() {
		m_handle = CreateMutexW(nullptr, FALSE, L"Local\\OptiScanDriveProfileWrite");
		if (!m_handle) return;
		const DWORD waitResult = WaitForSingleObject(m_handle, 15000);
		m_acquired = waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED;
	}

	~DriveProfileLock() {
		if (m_acquired) ReleaseMutex(m_handle);
		if (m_handle) CloseHandle(m_handle);
	}

	bool Acquired() const { return m_acquired; }

private:
	HANDLE m_handle = nullptr;
	bool m_acquired = false;
};
