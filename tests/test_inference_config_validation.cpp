#include "alfred/inference_config_validation.h"
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace alfred;
using nlohmann::json;
static void check(bool ok, const char* message) { if (!ok) { std::cerr << message << '\n'; std::exit(1); } }
int main() {
 AppConfig initial, candidate; std::unordered_map<std::string, std::string> stored; std::string error;
 const auto valid_patch = json::parse(R"({"n_ubatch":0,"n_threads":0,"repeat_last_n":-1,"cache_type_k":"q5_1"})");
 check(validate_inference_settings(initial, valid_patch, candidate, stored, error), "valid special values");
 check(candidate.n_ubatch == 0 && candidate.cache_type_k == "q5_1", "applied values");
 const auto previous = candidate.n_batch;
 for (const json& patch : std::vector<json>{json{{"n_batch", 0}}, json{{"n_batch", 8193}}, json{{"n_batch", "128"}}, json{{"n_batch", uint64_t(-1)}}, json{{"cache_type_v", "unknown"}}, json{{"temperature", std::numeric_limits<double>::infinity()}}, json{{"offload_kqv", 1}}, json::array()}) {
  check(!validate_inference_settings(initial, patch, candidate, stored, error), "invalid input accepted");
  check(candidate.n_batch == previous, "failure changed candidate");
 }
 for (const char* body : {R"({"n_batch":0})", R"({"n_ctx":511})", R"({"max_tokens":0})"}) {
  check(!validate_inference_settings(initial, json::parse(body), candidate, stored, error), body);
 }
 std::vector<std::string> invalid;
 restore_inference_settings(initial, {{"n_ctx", "4096"}, {"n_batch", "0"}, {"temperature", "nan"}, {"use_mmap", "0"}, {"top_k", "12suffix"}}, invalid);
 check(initial.n_ctx == 4096 && !initial.use_mmap, "legacy valid values preserved");
 check(initial.n_batch == AppConfig{}.n_batch, "legacy invalid n_batch kept its default");
 check(invalid.size() == 3, "legacy invalid fields");
 std::cout << "inference config validation passed\n";
}
