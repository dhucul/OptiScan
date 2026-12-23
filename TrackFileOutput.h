#pragma once
#include "ArtifactTransaction.h"

template<class WriteWav, class EncodeFlac, class Validate>
bool StageTrackArtifact(ArtifactTransaction& album, const std::wstring& base, bool flac,
    WriteWav writeWav, EncodeFlac encodeFlac, Validate validate,
    std::wstring& stagedPath, bool& fallback) {
    stagedPath.clear();
    fallback = false;
    if (album.Stopped()) return false;
    // Each track drops its temporary PCM before encoding the next one.
    ArtifactTransaction scratch{std::filesystem::path(base), [&] { return album.Stopped(); }};
    const auto wav = scratch.ScratchFile(L"audio.wav");
    const auto encoded = scratch.ScratchFile(L"audio.flac");
    if (wav.empty() || encoded.empty() || !writeWav(wav.wstring()) || album.Stopped()) return false;

    auto stage = [&](bool compressed) {
        return album.StageChecked(base + (compressed ? L".flac" : L".wav"),
            compressed ? encoded : wav, [&](const auto& file) {
                return validate(file.wstring(), compressed, scratch);
            });
    };
    if (flac && encodeFlac(wav.wstring(), encoded.wstring(), scratch))
        stagedPath = stage(true).wstring();
    if (stagedPath.empty() && !album.Stopped()) {
        stagedPath = stage(false).wstring();
        fallback = flac && !stagedPath.empty();
    }
    return !stagedPath.empty() && !album.Stopped();
}
