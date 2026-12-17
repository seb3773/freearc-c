// cls-xtool - compression/decompression engine and XTPK v1 container.
#pragma once
#include "xtool_base.hpp"
#include "xtool_oodle.hpp"
#include "xtool_codecs.hpp"
#include "xtool_ini.hpp"
#include "xtool_plugins.hpp"
#include "xtool_parsers.hpp"

namespace xtool {

struct Prepared {
  Options opt;
  OodleLib oodle;
  IniDB ini;
  PluginManager plugins;
  std::vector<StageSpec> crypto_seeds;
};

// Parse and validate options, load Oodle/ini/plugins. Returns CLS_OK or a negative CLS_ERROR_*.
int engine_prepare(const std::string& param_str, Prepared& p);

// Streaming compress/decompress via CLS callbacks. Throws Error{code} on failure.
void engine_compress(Prepared& p, CLS_CALLBACK* cb, void* inst);
void engine_decompress(Prepared& p, CLS_CALLBACK* cb, void* inst);

} // namespace xtool
