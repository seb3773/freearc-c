// cls-xtool - compression/decompression engine and XTPK v1 container.
#pragma once
#include "xtool_base.hpp"
#include "xtool_oodle.hpp"
#include "xtool_codecs.hpp"
#include "xtool_ini.hpp"
#include "xtool_db.hpp"
#include "xtool_plugins.hpp"
#include "xtool_parsers.hpp"

namespace xtool {

struct Prepared {
  Options opt;
  Options decomp_opt;
  OodleLib oodle;
  IniDB ini;
  XtlDB xtl;
  PluginManager plugins;
  std::vector<StageSpec> crypto_seeds;
};

// Parse and validate options, load Oodle/ini/plugins. Returns CLS_OK or a negative CLS_ERROR_*.
// When for_decompress is true, compression-only .xtl databases are skipped and absent
// compression-time database/ini tokens do not fail extraction.
int engine_prepare(const std::string& param_str, Prepared& p, bool for_decompress = false);

// Streaming compress/decompress via CLS callbacks. Throws Error{code} on failure.
void engine_compress(Prepared& p, CLS_CALLBACK* cb, void* inst);
void engine_decompress(Prepared& p, CLS_CALLBACK* cb, void* inst);

} // namespace xtool
