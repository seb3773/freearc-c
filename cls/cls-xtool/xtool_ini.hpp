// cls-xtool - declarative .ini engine (PrecompINI port): parser, expression
// evaluator, resource sections and stream scanning.
#pragma once
#include "xtool_base.hpp"
#include "xtool_codecs.hpp"

namespace xtool {

struct IniField {
  std::string name; // lowercase
  int size = 0;
  int64_t position = 0;
  bool before_stream = true;
  bool is_signature = false;
  bool is_footer = false;
  bool is_stream = false;
  std::vector<uint8_t> data; // signature/footer byte pattern
  double value = 0;
};

struct IniStream {
  std::string ini_path;
  std::string ini_stem;
  std::string section;
  std::string name;
  std::string codec_str;
  bool big_endian = false;
  std::vector<IniField> structure;
  std::vector<std::string> conditions;
  std::vector<std::pair<std::string, std::string>> custom_exprs; // key, expr
  std::string stream_offset_expr = "0";
  std::string old_size_expr = "0";
  std::string new_size_expr = "0";
  std::string depth_size_expr = "0";
  bool enabled = false;
  bool explicitly_included = false;
  int sig_index = -1;
  bool has_precomp_exe = false;
  bool precomp_whole = false;
  std::shared_ptr<PrecompExeConfig> precomp_cfg;
  std::vector<StageSpec> stages;
  bool valid = false;
};

struct IniCounter {
  std::string start_s;
  std::string end_s;
  std::string step_s;
};

struct IniStreamList {
  std::string ini_path;
  std::string ini_stem;
  std::string section;
  std::string name;
  std::string codec_str;
  bool big_endian = false;
  std::vector<IniField> structure1;
  std::vector<IniField> structureN;
  std::vector<IniField> structureS;
  std::vector<IniCounter> counters;
  std::vector<std::string> conditions1;
  std::vector<std::string> conditionsN;
  std::vector<std::string> conditionsS;
  std::vector<std::pair<std::string, std::string>> custom_exprs;
  std::string stream_position_expr;
  std::string stream_offset_expr = "0";
  std::string old_size_expr = "0";
  std::string new_size_expr = "0";
  std::string depth_size_expr = "0";
  bool enabled = false;
  bool explicitly_included = false;
  int sig_index = -1;
  int64_t struct1_total_size = 0;
  bool has_precomp_exe = false;
  bool precomp_whole = false;
  std::shared_ptr<PrecompExeConfig> precomp_cfg;
  std::vector<StageSpec> stages;
  bool valid = false;
};

struct PrecompExeDecl {
  PrecompExeConfig cfg;
  std::vector<std::string> names; // lowercase codec names
  bool standalone = true;
  bool selected = false;
  bool from_explicit_ini = false;
};

struct IniExprContext {
  std::map<std::string, double> vars; // lowercase names
};

// Evaluate an xtool/PrecompINI expression. Returns false on syntax/unknown var.
bool ini_eval_expr(const std::string& expr, const IniExprContext& ctx, double& out);

struct IniDB {
  std::vector<IniStream> streams;
  std::vector<IniStreamList> stream_lists;
  std::vector<PrecompExeDecl> precomp_exes;
  std::map<std::string, std::vector<uint8_t>> resources; // lowercase key -> bytes
  std::vector<std::string> ini_dirs;
  // Load all relevant .ini files. Mutates opt.plugin_dirs (adds ini directories)
  // and resolves/activates streams according to selected names/ini= options.
  // include_cwd MUST be false on decompression so untrusted cwd .ini files are never auto-loaded.
  bool load(Options& opt, bool include_cwd = true);
  // Parse codec chains for enabled streams and resolve PrecompEXE paths.
  // Returns false when an enabled/selected PrecompEXE executable is missing
  // or unusable (hard error, no silent literal fallback).
  bool finalize(const Options& opt);
  // True if token matched an ini stem or stream Name (enables streams).
  bool select_token(const std::string& tok, bool& matched);
};

// Scan chunk data with an enabled ini stream or stream list; appends candidates.
void ini_scan_stream(const IniStream& s, const uint8_t* data, size_t len, const Options& opt,
                     const std::map<std::string, std::vector<uint8_t>>& resources,
                     std::vector<Candidate>& out);
void ini_scan_stream_list(const IniStreamList& s, const uint8_t* data, size_t len, const Options& opt,
                          const std::map<std::string, std::vector<uint8_t>>& resources,
                          std::vector<Candidate>& out);

} // namespace xtool
