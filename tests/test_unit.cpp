#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "simpler/config.hpp"
#include "simpler/gguf.hpp"
#include "simpler/hardware.hpp"
#include "simpler/http.hpp"
#include "simpler/json.hpp"
#include "simpler/optimizer.hpp"
#include "simpler/platform.hpp"
#include "simpler/registry.hpp"
#include "simpler/term.hpp"
#include "simpler/util.hpp"
#include "simpler/web_assets.hpp"

namespace fs = std::filesystem;
using namespace simpler;

namespace {

void set_env_var(const char* k, const char* v) {
#ifdef _WIN32
  ::_putenv_s(k, v);
#else
  ::setenv(k, v, 1);
#endif
}

void unset_env_var(const char* k) {
#ifdef _WIN32
  ::_putenv_s(k, "");
#else
  ::unsetenv(k);
#endif
}

int g_failed = 0;
int g_passed = 0;

void check(bool cond, const char* expr, int line) {
  if (cond) {
    ++g_passed;
  } else {
    ++g_failed;
    std::cerr << "FAIL line " << line << ": " << expr << "\n";
  }
}

#define CHECK(x) check((x), #x, __LINE__)

// Write a minimal valid GGUF v3 file for testing header parsing & registry.
void write_synthetic_gguf(const std::string& path,
                          const std::string& arch,
                          const std::string& name,
                          uint32_t layers,
                          uint32_t ctx,
                          uint32_t embd,
                          uint32_t heads,
                          uint32_t kv_heads,
                          uint32_t file_type,
                          bool with_template) {
  std::ofstream f(path, std::ios::binary);
  auto w_u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  auto w_u64 = [&](uint64_t v) { f.write(reinterpret_cast<const char*>(&v), 8); };
  auto w_str = [&](const std::string& s) {
    w_u64(s.size());
    f.write(s.data(), static_cast<std::streamsize>(s.size()));
  };
  auto kv_str = [&](const std::string& k, const std::string& v) {
    w_str(k); w_u32(8); w_str(v);
  };
  auto kv_u32 = [&](const std::string& k, uint32_t v) {
    w_str(k); w_u32(4); w_u32(v);
  };

  uint64_t kv_count = 9 + (with_template ? 1 : 0);
  f.write("GGUF", 4);
  w_u32(3);        // version 3
  w_u64(0);        // tensor_count
  w_u64(kv_count); // kv_count

  kv_str("general.architecture", arch);
  kv_str("general.name", name);
  kv_u32("general.file_type", file_type);
  kv_u32(arch + ".block_count", layers);
  kv_u32(arch + ".context_length", ctx);
  kv_u32(arch + ".embedding_length", embd);
  kv_u32(arch + ".attention.head_count", heads);
  kv_u32(arch + ".attention.head_count_kv", kv_heads);
  // Include a small string array mimicking tokenizer.ggml.tokens to test skipping.
  w_str("tokenizer.ggml.tokens");
  w_u32(9); // ARRAY
  w_u32(8); // STRING
  w_u64(3);
  w_str("hello"); w_str("world"); w_str("!");
  if (with_template) {
    kv_str("tokenizer.chat_template", "{% for m in messages %}{{ m.content }}{% endfor %}");
  }
}

void test_json() {
  Json j;
  std::string err;
  CHECK(Json::parse(R"({"a":1,"b":-2.5,"c":[true,false,null,"hi\n\"\\"],"d":{"u":"\u0041\uD83D\uDE00"}})", j, err));
  CHECK(j["a"].as_int() == 1);
  CHECK(std::abs(j["b"].as_double() - (-2.5)) < 1e-9);
  CHECK(j["c"].size() == 4);
  CHECK(j["c"].at(0).as_bool() == true);
  CHECK(j["c"].at(2).is_null());
  CHECK(j["c"].at(3).as_string() == "hi\n\"\\");
  CHECK(j["d"]["u"].as_string() == "A\xF0\x9F\x98\x80");
  CHECK(!j.contains("missing"));
  j.erase("a");
  CHECK(!j.contains("a"));

  // Round-trip pretty dump.
  Json rt;
  CHECK(Json::parse(j.dump(2), rt, err));
  CHECK(rt["d"]["u"].as_string() == j["d"]["u"].as_string());

  // Invalid inputs.
  CHECK(!Json::parse("{bad}", j, err));
  CHECK(!Json::parse("[1, 2", j, err));
  CHECK(!Json::parse("01", j, err));
  CHECK(!Json::parse("123 trailing", j, err));
}

void test_util_and_sha256() {
  CHECK(parse_bytes("6GB").value_or(0) == 6 * kGiB);
  CHECK(parse_bytes("512 MB").value_or(0) == 512 * kMiB);
  CHECK(parse_bytes("1.5GiB").value_or(0) == 1536 * kMiB);
  CHECK(parse_bytes("4096").value_or(0) == 4096);
  CHECK(parse_bytes("auto").value_or(99) == 0);
  CHECK(!parse_bytes("-5GB").has_value());
  CHECK(!parse_bytes("abc").has_value());

  CHECK(parse_duration_sec("5m").value_or(-1) == 300);
  CHECK(parse_duration_sec("1h30m").value_or(-1) == 5400);
  CHECK(parse_duration_sec("45s").value_or(-1) == 45);
  CHECK(parse_duration_sec("120").value_or(-1) == 120);
  CHECK(parse_duration_sec("never").value_or(-1) == 0);
  CHECK(parse_duration_sec("0").value_or(-1) == 0);
  CHECK(!parse_duration_sec("10x").has_value());

  CHECK(sanitize_filename("../../etc/passwd") == "passwd");
  CHECK(sanitize_filename("..hidden.gguf") == "hidden.gguf");
  CHECK(normalize_hf_url("https://huggingface.co/a/b/blob/main/m.gguf") ==
        "https://huggingface.co/a/b/resolve/main/m.gguf");

  // FIPS 180-4 SHA-256 test vectors.
  CHECK(sha256_string("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(sha256_string("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(sha256_string("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

void test_config_yaml() {
  Config cfg = Config::defaults();
  std::string err;
  std::string yaml = R"(
# sample comment
server:
  host: 0.0.0.0
  port: 12345
memory:
  max_ram: 6GB
  keep_alive: 10m
  strict_ram: false
inference:
  kv_cache: q8_0
  flash_attn: on
  extra_args:
    - "--metrics"
    - "--cont-batching"
aliases:
  fast: smollm2:360m
)";
  CHECK(cfg.apply_yaml(yaml, err));
  CHECK(cfg.host == "0.0.0.0");
  CHECK(cfg.port == 12345);
  CHECK(cfg.max_ram_bytes == 6 * kGiB);
  CHECK(cfg.keep_alive_sec == 600);
  CHECK(cfg.strict_ram == false);
  CHECK(cfg.kv_cache_k == "q8_0");
  CHECK(cfg.kv_cache_v == "q8_0");
  CHECK(cfg.flash_attn == "on");
  CHECK(cfg.extra_args.size() == 2 && cfg.extra_args[0] == "--metrics");
  CHECK(cfg.custom_aliases["fast"] == "smollm2:360m");

  // Env override.
  set_env_var("SIMPLER_PORT", "19999");
  set_env_var("SIMPLER_KV_CACHE", "q4_0");
  CHECK(cfg.apply_env(err));
  CHECK(cfg.port == 19999);
  CHECK(cfg.kv_cache_k == "q4_0" && cfg.kv_cache_v == "q4_0");
  unset_env_var("SIMPLER_PORT");
  unset_env_var("SIMPLER_KV_CACHE");
}

void test_gguf_and_kv_math() {
  fs::path tmp = fs::temp_directory_path() / "simpler_unit_test.gguf";
  // Llama 3.1 8B geometry: 32 layers, 32 heads, 8 kv heads, embd 4096 (head_dim=128), ctx 131072, Q4_K_M (15).
  write_synthetic_gguf(tmp.string(), "llama", "Meta-Llama-3.1-8B-Instruct",
                       32, 131072, 4096, 32, 8, 15, true);
  GgufInfo info;
  std::string err;
  CHECK(read_gguf_info(tmp.string(), info, err));
  CHECK(info.version == 3);
  CHECK(info.architecture == "llama");
  CHECK(info.quantization == "Q4_K_M");
  CHECK(info.block_count == 32);
  CHECK(info.context_length == 131072);
  CHECK(info.head_count == 32);
  CHECK(info.head_count_kv == 8);
  CHECK(info.key_length == 128);
  CHECK(info.value_length == 128);
  CHECK(info.has_chat_template == true);

  // Exact KV cache per token:
  // f16: 32 * 8 * (128*2 + 128*2) = 131072 bytes (128 KiB/tok)
  // q8_0: 32 * 8 * (128*34/32 * 2) = 69632 bytes (68 KiB/tok)
  // q4_0: 32 * 8 * (128*18/32 * 2) = 36864 bytes (36 KiB/tok)
  CHECK(std::abs(info.kv_bytes_per_token("f16", "f16") - 131072.0) < 0.01);
  CHECK(std::abs(info.kv_bytes_per_token("q8_0", "q8_0") - 69632.0) < 0.01);
  CHECK(std::abs(info.kv_bytes_per_token("q4_0", "q4_0") - 36864.0) < 0.01);
  fs::remove(tmp);
}

void test_optimizer() {
  GgufInfo llama8b;
  llama8b.file_size = static_cast<uint64_t>(4.6 * static_cast<double>(kGiB));
  llama8b.architecture = "llama";
  llama8b.name = "Meta-Llama-3.1-8B-Instruct";
  llama8b.block_count = 32;
  llama8b.context_length = 131072;
  llama8b.embedding_length = 4096;
  llama8b.head_count = 32;
  llama8b.head_count_kv = 8;
  llama8b.total_kv_heads = 256;
  llama8b.key_length = 128;
  llama8b.value_length = 128;
  llama8b.has_chat_template = true;

  Config cfg = Config::defaults();
  HardwareInfo cpu16;
  cpu16.ram_total = 16 * kGiB;
  cpu16.ram_available = 14 * kGiB;
  cpu16.cpu_cores = 8;

  // 1. Comfortable 12 GB budget -> lossless f16 KV cache & large context up to max_auto_ctx (32768).
  LoadOverrides ov1;
  ov1.max_ram_bytes = 12 * kGiB;
  LoadPlan p1 = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov1);
  CHECK(p1.ok);
  CHECK(p1.kv_cache_k == "f16" && p1.kv_cache_v == "f16");
  CHECK(p1.n_ctx == 32768);
  CHECK(p1.n_gpu_layers == 0);
  CHECK(p1.est_ram_bytes <= p1.ram_budget);
  CHECK(p1.use_jinja == true);
  CHECK(p1.sampling.family == "llama3");

  // 2. 6 GiB binary budget leaves ~1.15 GiB after 4.6 GiB weights -> lossless f16 fits 8K!
  LoadOverrides ov2a;
  ov2a.max_ram_bytes = 6 * kGiB;
  LoadPlan p2a = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov2a);
  CHECK(p2a.ok);
  CHECK(p2a.kv_cache_k == "f16" && p2a.kv_cache_v == "f16");
  CHECK(p2a.n_ctx >= 8192);
  CHECK(p2a.est_ram_bytes <= 6 * kGiB);

  // 2b. Tighter 5.5 GiB budget -> auto-steps down to q8_0 + flash-attn on to exceed 8K ctx!
  LoadOverrides ov2;
  ov2.max_ram_bytes = 5632 * kMiB; // 5.5 GiB
  LoadPlan p2 = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov2);
  CHECK(p2.ok);
  CHECK(p2.kv_cache_k == "q8_0" && p2.kv_cache_v == "q8_0");
  CHECK(p2.flash_attn == "on");
  CHECK(p2.n_ctx >= 8192);
  CHECK(p2.est_ram_bytes <= 5632 * kMiB);

  // 2c. Very tight 5.2 GiB budget -> auto-steps down to q4_0 + flash-attn on!
  LoadOverrides ov2c;
  ov2c.max_ram_bytes = 5325 * kMiB; // ~5.2 GiB
  LoadPlan p2c = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov2c);
  CHECK(p2c.ok);
  CHECK(p2c.kv_cache_k == "q4_0" && p2c.kv_cache_v == "q4_0");
  CHECK(p2c.flash_attn == "on");
  CHECK(p2c.n_ctx >= 8192);
  CHECK(p2c.est_ram_bytes <= 5325 * kMiB);

  // 3. Explicit q4_0 yields strictly larger context than explicit f16 under same 6 GB cap.
  LoadOverrides ov_f16; ov_f16.max_ram_bytes = 6 * kGiB; ov_f16.kv_cache_k = "f16"; ov_f16.kv_cache_v = "f16";
  LoadOverrides ov_q4;  ov_q4.max_ram_bytes = 6 * kGiB;  ov_q4.kv_cache_k = "q4_0"; ov_q4.kv_cache_v = "q4_0";
  LoadPlan pf16 = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov_f16);
  LoadPlan pq4  = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov_q4);
  CHECK(pf16.ok && pq4.ok);
  CHECK(pq4.n_ctx > pf16.n_ctx * 2);

  // 4. Strict RAM refusal when 2 GB cap is too small for 4.6 GB weights.
  LoadOverrides ov_tiny;
  ov_tiny.max_ram_bytes = 2 * kGiB;
  LoadPlan ptiny = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov_tiny);
  CHECK(!ptiny.ok);
  CHECK(ptiny.error.find("exceeds") != std::string::npos);

  // 5. --allow-mmap-overflow permits streaming when strict_ram=false and working set fits.
  ov_tiny.strict_ram = false;
  LoadPlan pmmap = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov_tiny);
  CHECK(pmmap.ok && pmmap.mmap_oversubscribed);

  // 6. Quantized V cache with flash_attn=off rejected cleanly.
  LoadOverrides ov_bad;
  ov_bad.kv_cache_v = "q8_0";
  ov_bad.flash_attn = "off";
  LoadPlan pbad = compute_load_plan(llama8b, "llama3.1:8b", cpu16, cfg, ov_bad);
  CHECK(!pbad.ok);

  // 7. Discrete GPU (8 GB VRAM + 16 GB RAM) -> full offload of 4.6 GB model!
  HardwareInfo gpu8 = cpu16;
  gpu8.gpus.push_back({"RTX 4060", "nvidia", 8 * kGiB, 7800 * kMiB, false});
  LoadPlan pgpu = compute_load_plan(llama8b, "llama3.1:8b", gpu8, cfg, {});
  CHECK(pgpu.ok);
  CHECK(pgpu.n_gpu_layers == 33); // 32 layers + output head
  CHECK(pgpu.est_vram_bytes <= pgpu.vram_budget);

  // 8. Discrete GPU (4 GB VRAM + 16 GB RAM) -> partial GPU offload, rest on CPU.
  HardwareInfo gpu4 = cpu16;
  gpu4.gpus.push_back({"GTX 1650", "nvidia", 4 * kGiB, 3800 * kMiB, false});
  LoadPlan ppart = compute_load_plan(llama8b, "llama3.1:8b", gpu4, cfg, {});
  CHECK(ppart.ok);
  CHECK(ppart.n_gpu_layers > 0 && ppart.n_gpu_layers < 32);
  CHECK(ppart.est_vram_bytes <= ppart.vram_budget);
  CHECK(ppart.est_ram_bytes <= ppart.ram_budget);

  // 9. Unified memory (Apple Silicon 16 GB) -> does NOT double count VRAM + RAM.
  HardwareInfo mac16;
  mac16.ram_total = 16 * kGiB;
  mac16.ram_available = 12 * kGiB;
  mac16.cpu_cores = 10;
  mac16.gpus.push_back({"Apple M3 GPU", "apple", 12 * kGiB, 12 * kGiB, true});
  LoadOverrides ov_mac;
  ov_mac.max_ram_bytes = 6 * kGiB;
  LoadPlan pmac = compute_load_plan(llama8b, "llama3.1:8b", mac16, cfg, ov_mac);
  CHECK(pmac.ok);
  CHECK(pmac.unified_memory);
  CHECK(pmac.est_ram_bytes <= 6 * kGiB);
  CHECK(pmac.n_gpu_layers > 0);
}

void test_registry_aliases() {
  Config cfg = Config::defaults();
  cfg.custom_aliases["tiny"] = "smollm2:360m";
  ModelRegistry reg(cfg);

  std::string name, fn, url, err;
  bool is_local = true;
  CHECK(reg.resolve_source("llama3.2", "", name, fn, url, is_local, err));
  CHECK(!is_local);
  CHECK(name == "llama3.2:3b");
  CHECK(url.find("bartowski/Llama-3.2-3B-Instruct-GGUF/resolve/main/Llama-3.2-3B-Instruct-Q4_K_M.gguf") != std::string::npos);

  CHECK(reg.resolve_source("tiny", "", name, fn, url, is_local, err));
  CHECK(name == "smollm2:360m");

  CHECK(reg.resolve_source("https://huggingface.co/org/repo/blob/main/Test-Q4_K_M.gguf", "mytest",
                           name, fn, url, is_local, err));
  CHECK(name == "mytest");
  CHECK(url == "https://huggingface.co/org/repo/resolve/main/Test-Q4_K_M.gguf");
}

void test_web_and_http_helpers() {
  CHECK(url_decode("llama3.2%3A3b") == "llama3.2:3b");
  CHECK(url_decode("a+b%20c") == "a b c");
  CHECK(url_decode("plain") == "plain");

  WebAsset a;
  CHECK(lookup_web_asset("/", a) && a.size > 100 && std::string(a.content_type).find("text/html") != std::string::npos);
  CHECK(lookup_web_asset("/ui", a) && a.size > 100);
  CHECK(lookup_web_asset("/assets/app.css", a) && a.size > 100);
  CHECK(lookup_web_asset("/assets/app.js", a) && a.size > 100);
  CHECK(lookup_web_asset("/favicon.svg", a) && a.size > 50);
  CHECK(!lookup_web_asset("/does-not-exist", a));

  set_env_var("NO_COLOR", "1");
  CHECK(!term::color_enabled(STDOUT_FILENO));
  CHECK(term::bold("hi") == "hi");
  CHECK(term::meter(50, 100, 10) == "[#####-----]");
  unset_env_var("NO_COLOR");
}

} // namespace

int main() {
  test_json();
  test_util_and_sha256();
  test_config_yaml();
  test_gguf_and_kv_math();
  test_optimizer();
  test_registry_aliases();
  test_web_and_http_helpers();

  std::cout << "Unit tests: " << g_passed << " passed, " << g_failed << " failed.\n";
  return g_failed == 0 ? 0 : 1;
}
