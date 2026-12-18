// cls-xtool - PrecompEXE external CLI plugin engine (precompressor/PrecompEXE.pas
// compatible command templates, invoked through the Exec/ExecStdin callbacks).
#pragma once
#include "xtool_base.hpp"
#include "xtool_codecs.hpp"
#include "xtool_ini.hpp"

namespace xtool {

// Resolve cfg.exe_spec in the same directories as other resources (declaring
// .ini directory, loaded .ini directories, plugins=, module/bin dirs, cwd),
// check executable permission on POSIX, resolve workdir. Returns false if the
// executable or workdir cannot be resolved.
bool precomp_resolve(PrecompExeConfig& cfg, const Options& opt,
                     const std::vector<std::string>& ini_dirs);

// Transform a stream through the external CLI (decode=false: encode/pack,
// decode=true: restore). Uses ExecStdin (stdin/stdout capture) or Exec (file
// mode with <filein>/<fileout>) callbacks. Throws Error{CLS_ERROR_GENERAL} on
// missing/failed executable or invalid output.
void precomp_exec(const PrecompExeConfig& cfg, bool decode, const uint8_t* in, size_t in_len,
                  std::vector<uint8_t>& out, int64_t outsize_hint);

// Stage hooks (CID_PRECOMPEXE). Analyze encodes + validates inverse CLI output
// bit-exactly, stores the CLI output as unpacked payload and archives the
// command configuration in ext. Reconstruct runs the decode command.
bool precomp_stage_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                           std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                           const Options& opt);
bool precomp_stage_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                               const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                               const Options& opt, const IniDB* ini = nullptr);

} // namespace xtool
