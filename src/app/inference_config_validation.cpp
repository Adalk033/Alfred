#include "alfred/inference_config_validation.h"
#include <cmath>
#include <limits>
#include <stdexcept>

namespace alfred {
using json = nlohmann::json;
namespace {
struct IntField { const char* name; int AppConfig::* member; int min; int max; };
struct FloatField { const char* name; float AppConfig::* member; double min; double max; };
struct BoolField { const char* name; bool AppConfig::* member; };
const IntField ints[] = {
 {"n_ctx", &AppConfig::n_ctx, 512, 131072}, {"n_gpu_layers", &AppConfig::n_gpu_layers, 0, 999},
 {"n_batch", &AppConfig::n_batch, 1, 8192}, {"n_threads", &AppConfig::n_threads, 0, 256},
 {"max_tokens", &AppConfig::max_tokens, 1, 131072},
 {"seed", &AppConfig::seed, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()},
 {"n_ubatch", &AppConfig::n_ubatch, 0, 8192}, {"n_threads_batch", &AppConfig::n_threads_batch, 0, 256},
 {"flash_attn", &AppConfig::flash_attn, -1, 1}, {"top_k", &AppConfig::top_k, 0, 1000},
 {"repeat_last_n", &AppConfig::repeat_last_n, -1, 4096}
};
const FloatField floats[] = {
 {"temperature", &AppConfig::temperature, 0, 2}, {"top_p", &AppConfig::top_p, 0, 1},
 {"min_p", &AppConfig::min_p, 0, 1}, {"repeat_penalty", &AppConfig::repeat_penalty, 0.5, 2}
};
const BoolField bools[] = {{"offload_kqv", &AppConfig::offload_kqv}, {"use_mmap", &AppConfig::use_mmap},
 {"use_mlock", &AppConfig::use_mlock}, {"thinking_enabled", &AppConfig::thinking_enabled}};
bool cache_valid(const std::string& v) {
 return v == "f16" || v == "q8_0" || v == "q4_0" || v == "q5_0" || v == "q5_1" || v == "q4_1";
}
}
std::mutex& inference_settings_mutex() {
    static std::mutex mutex;
    return mutex;
}
std::mutex& inference_settings_writer_mutex() {
    static std::mutex mutex;
    return mutex;
}
void apply_inference_settings(AppConfig& target, const AppConfig& source) {
    for (const auto& field : ints) target.*(field.member) = source.*(field.member);
    for (const auto& field : floats) target.*(field.member) = source.*(field.member);
    for (const auto& field : bools) target.*(field.member) = source.*(field.member);
    target.cache_type_k = source.cache_type_k;
    target.cache_type_v = source.cache_type_v;
}
AppConfig copy_inference_settings(const AppConfig& source) {
    AppConfig copy;
    apply_inference_settings(copy, source);
    return copy;
}
const std::vector<std::string>& inference_setting_names() {
 static const std::vector<std::string> names = [] {
  std::vector<std::string> result;
  for (const auto& f : ints) result.emplace_back(f.name);
  for (const auto& f : floats) result.emplace_back(f.name);
  for (const auto& f : bools) result.emplace_back(f.name);
  result.emplace_back("cache_type_k"); result.emplace_back("cache_type_v"); return result;
 }();
 return names;
}
bool validate_inference_settings(const AppConfig& current, const json& patch, AppConfig& candidate,
 std::unordered_map<std::string, std::string>& persisted, std::string& error) {
 if (!patch.is_object()) { error = "La configuracion debe ser un objeto"; return false; }
 AppConfig next = current;
 std::unordered_map<std::string, std::string> values;
 auto fail = [&](const std::string& name) { error = "Ajuste invalido: " + name; return false; };
 for (const auto& f : ints) if (patch.contains(f.name)) {
  const auto& v = patch.at(f.name);
  if (!v.is_number_integer()) return fail(f.name);
  // Reject unsigned values that would overflow before checking the field's bounds.
  if (v.is_number_unsigned() && v.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int>::max()))
   return fail(f.name);
  const auto n = v.get<int64_t>();
  if (n < f.min || n > f.max) return fail(f.name);
  next.*(f.member) = static_cast<int>(n); values[f.name] = std::to_string(n);
 }
 for (const auto& f : floats) if (patch.contains(f.name)) {
  const auto& v = patch.at(f.name); if (!v.is_number()) return fail(f.name);
  double n = v.get<double>(); if (!std::isfinite(n) || n < f.min || n > f.max) return fail(f.name);
  next.*(f.member) = static_cast<float>(n); values[f.name] = json(next.*(f.member)).dump();
 }
 for (const auto& f : bools) if (patch.contains(f.name)) {
  const auto& v = patch.at(f.name); if (!v.is_boolean()) return fail(f.name);
  bool b = v.get<bool>(); next.*(f.member) = b; values[f.name] = b ? "true" : "false";
 }
 for (const char* name : {"cache_type_k", "cache_type_v"}) if (patch.contains(name)) {
  const auto& v = patch.at(name); if (!v.is_string()) return fail(name);
  const auto s = v.get<std::string>(); if (!cache_valid(s)) return fail(name);
  if (std::string(name) == "cache_type_k") next.cache_type_k = s; else next.cache_type_v = s;
  values[name] = s;
 }
 candidate = std::move(next); persisted = std::move(values); error.clear(); return true;
}
void restore_inference_settings(AppConfig& config, const std::unordered_map<std::string, std::string>& settings,
 std::vector<std::string>& invalid_fields) {
 for (const auto& name : inference_setting_names()) {
  auto it = settings.find(name); if (it == settings.end()) continue;
  json v;
  try {
   if (name == "cache_type_k" || name == "cache_type_v") v = it->second;
   else if (name == "offload_kqv" || name == "use_mmap" || name == "use_mlock" || name == "thinking_enabled") {
    if (it->second == "true" || it->second == "1") v = true;
    else if (it->second == "false" || it->second == "0") v = false;
    else throw std::invalid_argument("invalid boolean");
   } else v = json::parse(it->second);
   AppConfig candidate; std::unordered_map<std::string, std::string> ignored; std::string error;
   if (!validate_inference_settings(config, json{{name, v}}, candidate, ignored, error)) throw std::invalid_argument("invalid setting");
   apply_inference_settings(config, candidate);
  } catch (const std::exception&) { invalid_fields.push_back(name); }
 }
}
}
