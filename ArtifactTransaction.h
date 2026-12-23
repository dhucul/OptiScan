#pragma once
#include <windows.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <share.h>
#include <iostream>
#include <vector>

// Stage a complete artifact set beside its destination. Existing outputs are
// moved to private backups only when all staged streams have closed successfully.
class ArtifactTransaction {
    using BackupCheck = bool (*)(const std::filesystem::path&);
    struct Entry {
        std::filesystem::path target, staged, backup;
        bool backedUp = false, installed = false;
        BackupCheck checkBackup = nullptr;
        bool existed = false;
        std::unique_ptr<std::ifstream> hold;
    };
    std::filesystem::path directory;
    std::vector<Entry> entries;
    bool retainRecovery = false;
public:
    using ConfirmReplacement = std::function<bool(const std::vector<std::filesystem::path>&)>;
private:
    std::function<bool()> cancelled;
    ConfirmReplacement confirm;
public:
    bool Stopped() const { return cancelled && cancelled(); }
    explicit ArtifactTransaction(const std::filesystem::path& base,
        std::function<bool()> stop = {}, ConfirmReplacement replace = {})
        : cancelled(std::move(stop)), confirm(std::move(replace)) {
        static std::atomic<unsigned long> sequence{0};
        for (int attempt = 0; attempt < 100; ++attempt) {
            auto candidate = base.parent_path() / (L".optiscan-stage-" +
                std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64()) + L"-" +
                std::to_wstring(sequence.fetch_add(1)));
            std::error_code ec;
            if (std::filesystem::create_directory(candidate, ec)) {
                directory = candidate;
                break;
            }
            if (ec && ec != std::errc::file_exists) break;
        }
    }
    ArtifactTransaction(const ArtifactTransaction&) = delete;
    ArtifactTransaction& operator=(const ArtifactTransaction&) = delete;
    ~ArtifactTransaction() {
        entries.clear(); // release any read locks before cleaning up staging
        if (!directory.empty() && !retainRecovery) {
            std::error_code ec;
            std::filesystem::remove_all(directory, ec);
        }
    }
    // For a protected destination, check the actual file moved into our
    // backup directory. It may have changed since the caller inspected it.
    std::filesystem::path Stage(const std::filesystem::path& target, BackupCheck check = nullptr) {
        if (directory.empty()) return {};
        const auto index = std::to_wstring(entries.size());
        Entry entry{target, directory / (L"new-" + index), directory / (L"old-" + index)};
        entry.checkBackup = check;
        entries.push_back(std::move(entry));
        return entries.back().staged;
    }
    // Keep the final filenames together in a private directory so image
    // verification, relative CUE references and manifest hashes agree.
    std::filesystem::path NamedPath(const std::filesystem::path& target) const {
        if (directory.empty() || !target.has_filename()) return {};
        return directory / L"image" / target.filename();
    }
    std::filesystem::path StageNamed(const std::filesystem::path& target) {
        const auto staged = NamedPath(target);
        if (staged.empty()) return {};
        std::error_code ec;
        std::filesystem::create_directory(staged.parent_path(), ec);
        if (ec) return {};
        const auto index = std::to_wstring(entries.size());
        entries.push_back({target, staged, directory / (L"old-" + index)});
        return staged;
    }
    // Validate the actual staged file and deny writes and renames through
    // hashing and confirmation. A rejected candidate (e.g. a broken encode)
    // stays private and is excluded from the commit.
    template<class Validate>
    std::filesystem::path StageChecked(const std::filesystem::path& target,
        const std::filesystem::path& candidate, Validate validate) {
        if (Stopped()) return {};
        const auto staged = StageNamed(target);
        if (staged.empty()) return {};
        if (MoveFileExW(candidate.c_str(), staged.c_str(), MOVEFILE_WRITE_THROUGH)) {
            auto& hold = entries.back().hold;
            hold = std::make_unique<std::ifstream>(staged.c_str(),
                std::ios::binary | std::ios::ate, _SH_DENYWR);
            if (*hold && hold->tellg() > 0 && !Stopped() && validate(staged)) return staged;
            hold.reset();
            // Let the per-track scratch directory reclaim rejected encodes.
            MoveFileExW(staged.c_str(), candidate.c_str(), MOVEFILE_WRITE_THROUGH);
        }
        entries.pop_back();
        return {};
    }
    // A retired artifact stays in the backup set until the entire commit
    // succeeds. Recheck the moved file before allowing it to be discarded.
    bool StageRemoval(const std::filesystem::path& target, BackupCheck check) {
        if (directory.empty() || !check) return false;
        const auto index = std::to_wstring(entries.size());
        entries.push_back({target, {}, directory / (L"old-" + index), false, false, check});
        return true;
    }
    // A child process may still have an outstanding write in this directory.
    void RetainScratch() noexcept { retainRecovery = true; }
    std::filesystem::path ScratchFile(const std::wstring& name) const {
        if (directory.empty() || name.empty() || name == L"." || name == L".." ||
            std::filesystem::path(name).filename() != name) return {};
        return directory / (L"scratch-" + name);
    }
    bool Commit() {
        if (directory.empty() || entries.empty() || Stopped()) return false;
        std::vector<std::filesystem::path> existing;
        for (auto& entry : entries) {
            std::error_code ec;
            if (!entry.staged.empty() && (!std::filesystem::is_regular_file(entry.staged, ec) || ec)) return false;
            const bool exists = std::filesystem::exists(entry.target, ec);
            if (ec || (exists && !std::filesystem::is_regular_file(entry.target, ec)) || ec)
                return false;
            entry.existed = exists;
            if (confirm && exists) existing.push_back(entry.target);
        }
        if (Stopped() || (!existing.empty() && !confirm(existing))) return false;
        for (auto& entry : entries) {
            if (Stopped()) return Rollback();
            const DWORD attributes = GetFileAttributesW(entry.target.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES) {
                // A newly appeared target was never presented for approval.
                if (confirm && (!entry.existed || (attributes & FILE_ATTRIBUTE_DIRECTORY))) return Rollback();
                if (!MoveFileExW(entry.target.c_str(), entry.backup.c_str(), MOVEFILE_WRITE_THROUGH))
                    return Rollback();
                entry.backedUp = true;
                if (entry.checkBackup && !entry.checkBackup(entry.backup)) return Rollback();
            }
            if (entry.staged.empty()) { // StageRemoval requires an existing, checked backup.
                if (!entry.backedUp) return Rollback();
                continue;
            }
            if (Stopped()) return Rollback();
            entry.hold.reset();
            if (!MoveFileExW(entry.staged.c_str(), entry.target.c_str(), MOVEFILE_WRITE_THROUGH))
                return Rollback();
            entry.installed = true;
        }
        if (Stopped()) return Rollback();
        return true;
    }
private:
    bool Rollback() {
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->installed && !DeleteFileW(it->target.c_str())) retainRecovery = true;
            // Never overwrite a file created by another writer during publication.
            if (it->backedUp && !MoveFileExW(it->backup.c_str(), it->target.c_str(),
                    MOVEFILE_WRITE_THROUGH)) retainRecovery = true;
        }
        if (retainRecovery)
            std::wcerr << L"Output rollback was incomplete. Previous files retained in: "
                       << directory.wstring() << L"\n";
        return false;
    }
};
