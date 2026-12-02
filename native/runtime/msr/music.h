// Music mods (#103): a player's own track (.ogg, .wav, .mp3, .flac) in place of one of the game's (.bcwav), from a game
// mod's romfs/ (sounds/streams/music/<the game's name>.ogg beside where the game has <name>.bcwav). The game's stream
// player takes only DSP-ADPCM (a PCM16 file stopped it at an assertion, 2026-12-01), so each track is made into one: its
// own sample rate, stereo, DSP-ADPCM with 8 predictors fitted to it, and looping as its tags say (LOOPSTART with
// LOOPLENGTH or LOOPEND, in samples, as many games' music mods give them; a .wav's smpl loop), else as the game's track
// does (the whole track). layered_fs.cpp converts them at start, once each (user/msr/music-cache).
#pragma once
#include <string>

namespace MsrMusic {

/// A track the converter reads, by its name's extension
bool IsTrack(const std::string& name);

struct Result {
    bool ok = false;
    std::string note;   ///< What was made ("44100 Hz, 182.3 s, loop 12.0-182.3 s from its tags"), or why not
};

/// The track at `source` (a UTF-8 path) as a BCWAV at `out`. `loops`: the game's track loops (the default when the track
/// has no loop of its own). Safe to run on several threads at once.
Result Convert(const std::string& source, bool loops, const std::string& out);

/// Changes when what Convert makes changes, so the cache's old files are made again
inline constexpr unsigned ConverterVersion = 1;

} // namespace MsrMusic
