// cls-xtool - built-in game format parsers ported from xtool-plugins.
#pragma once
#include "xtool_base.hpp"
#include "xtool_codecs.hpp"

namespace xtool {

// Run enabled built-in parsers over chunk data and append candidates.
// depth is the current recursion level (0 = top chunk).
void run_parsers(const Options& opt, OodleLib* oodle, const uint8_t* data, size_t len, int depth,
                 std::vector<Candidate>& out);

bool parser_enabled(const Options& opt, const char* name, bool oodle_available);

} // namespace xtool
