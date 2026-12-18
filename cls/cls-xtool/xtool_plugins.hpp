// cls-xtool - external _PrecompFuncs plugin host (Win64 PE x64 + POSIX ELF).
#pragma once
#include "xtool_base.hpp"
#include "xtool_codecs.hpp"
#include "xtool_plugin_abi.h"

namespace xtool {

// Host-side execution callbacks shared with PrecompEXE (same paths as
// cb_Exec / cb_ExecStdin, including CommandLine splitting and WorkDir).
bool host_exec_call(const std::string& exe, const std::string& args, const std::string& workdir);
bool host_exec_stdin_capture(const std::string& exe, const std::string& args, const std::string& workdir,
                             const uint8_t* in, size_t in_len, std::vector<uint8_t>& out);

struct OodleLib;

struct LoadedPlugin {
  void* handle = nullptr;
  std::string path;
  XPrecompInitFn init = nullptr;
  XPrecompFreeFn freefn = nullptr;
  XPrecompCodecFn codec = nullptr;
  XPrecompScan1Fn scan1 = nullptr;
  XPrecompScan2Fn scan2 = nullptr;
  XPrecompProcessFn process = nullptr;
  XPrecompRestoreFn restore = nullptr;
  std::vector<std::string> codecs;
  bool initialized = false;
  std::string command;
  void* prev = nullptr;
};

struct PluginCodecRef {
  int plugin = -1;
  std::string name;
  bool selected = false;
};

struct PluginManager {
  const Options* opt = nullptr;
  OodleLib* oodle = nullptr;
  std::vector<LoadedPlugin> plugins;
  std::vector<PluginCodecRef> codecs;
  XPrecompFuncs funcs{};

  // Callback runtime state (accessed via thread_local current manager).
  std::vector<void*> allocs;
  std::vector<std::vector<uint8_t>> resources;
  std::vector<std::string> resource_names;
  std::vector<std::vector<uint8_t>> storage;
  std::vector<std::string> transfers;
  mutable std::vector<uint8_t> out_buf;
  int64_t depth_stream_pos = 0;
  int depth_stream_old = 0, depth_stream_new = 0;
  int depth_stream_option = 0, depth_stream_resource = 0;
  std::string depth_stream_codec;
  bool depth_stream_added = false;

  // Scan state.
  std::vector<Candidate>* scan_out = nullptr;
  const uint8_t* scan_data = nullptr;
  size_t scan_len = 0;
  int scan_depth = 0;
  int scan_plugin = -1;

  // Output collector state.
  std::vector<uint8_t>* collector = nullptr;

  // Current plugin call guard.
  PluginManager* prev_tls = nullptr;
  bool tls_active = false;

  bool load(const Options& options, OodleLib* oodle_lib, bool for_decompress = false);
  void unload();
  bool select_token(const std::string& token, bool& matched);
  bool any_selected() const;
  void scan_chunk(const uint8_t* data, size_t len, int depth, std::vector<Candidate>& out);
  bool analyze_plugin(const Candidate& cand, const uint8_t* raw, size_t raw_len,
                      std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                      const Options& options, OodleLib* oodle_lib);
  bool reconstruct_plugin(const StageRecord& rec, const std::vector<uint8_t>& ext,
                          const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                          const Options& options);
  int find_codec(const std::string& name) const;

  void enter();
  void leave();
  ~PluginManager() { unload(); }
};

} // namespace xtool
