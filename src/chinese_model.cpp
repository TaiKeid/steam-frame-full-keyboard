// Native CPU inference for the pinned Chinese character models. The decoder
// follows the release settings and uses only the reading data shipped in its pack.
#include "chinese_model.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <ggml-alloc.h>
#include <ggml-backend.h>
#include <ggml-cpu.h>
#include <ggml.h>
#include <gguf.h>
#include <glib.h>
#include <json-c/json.h>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace framekeyboard {
namespace {
constexpr int HD = 64, NL = 8, MAXPOS = 65, BEAM = 192;
constexpr int native_rows = 8, reference_rows = 32;
constexpr int BOS = 1, UNK = 2, MAX_SPAN = 8;
constexpr float EPS = 1e-5f;
constexpr int max_syllable_letters = 7;
constexpr char erhua_suffix[] = "r";
constexpr char ending_punctuation[] = "，。？！；：、,.!?;:";
constexpr double prefix_attested_cost = 1.5, nondefault_cost = 3;
[[noreturn]] void die(const std::string& message) {
    throw std::runtime_error(message);
}
using Json = std::unique_ptr<json_object, decltype(&json_object_put)>;
Json json_file(const std::filesystem::path& path) {
    auto* p = json_object_from_file(path.c_str());
    if (!p || !json_object_is_type(p, json_type_object)) {
        if (p) {
            json_object_put(p);
        }
        die("Chinese model JSON unavailable");
    }
    return {p, json_object_put};
}
json_object* field(json_object* value, const char* key) {
    if (!json_object_is_type(value, json_type_object)) {
        die("Chinese model metadata is not an object");
    }
    json_object* out = nullptr;
    if (!json_object_object_get_ex(value, key, &out)) {
        die("Chinese model metadata is incomplete");
    }
    return out;
}
double finite_number_field(json_object* object, const char* key) {
    auto* value = field(object, key);
    // json-c coerces null, booleans and strings to numbers. A zero weight
    // must be explicit because it disables that part of the score.
    if (json_object_is_type(value, json_type_int) || json_object_is_type(value, json_type_double)) {
        const double number = json_object_get_double(value);
        if (std::isfinite(number)) {
            return number;
        }
    }
    die(std::string("Expected a finite number for Chinese decoder setting ") + key);
}
void verify_assets(const std::filesystem::path& directory, json_object* metadata) {
    auto* hashes = field(metadata, "sha256");
    if (!json_object_is_type(hashes, json_type_object) || json_object_object_length(hashes) == 0) {
        die("Chinese model checksums are missing");
    }
    json_object_object_foreach(hashes, name, hash) {
        const std::filesystem::path relative(name);
        if (relative.is_absolute() || std::any_of(relative.begin(), relative.end(),
                                                  [](const auto& part) { return part == ".."; })) {
            die("Invalid Chinese model asset name");
        }
        if (!json_object_is_type(hash, json_type_string)) {
            die("Invalid Chinese model checksum");
        }
        std::ifstream in(directory / relative, std::ios::binary);
        if (!in) {
            die("Chinese model asset unavailable");
        }
        std::unique_ptr<GChecksum, decltype(&g_checksum_free)> sum(g_checksum_new(G_CHECKSUM_SHA256),
                                                                   g_checksum_free);
        char buffer[65536];
        while (in) {
            in.read(buffer, sizeof(buffer));
            g_checksum_update(sum.get(), reinterpret_cast<const guchar*>(buffer),
                              static_cast<gssize>(in.gcount()));
        }
        if (!in.eof() || std::string(g_checksum_get_string(sum.get())) != json_object_get_string(hash)) {
            die("Chinese model asset checksum mismatch");
        }
    }
}
std::string string_field(json_object* value, const char* key) {
    auto* result = field(value, key);
    if (!json_object_is_type(result, json_type_string)) {
        die("Chinese model metadata field is not a string");
    }
    return json_object_get_string(result);
}
// These rules are shared by alignment, incremental search and final scoring.
// A successful short conversion alone cannot establish pack compatibility.
void validate_simplified_decoder(json_object* decoder) {
    auto* guided = field(decoder, "guided");
    auto* letters = field(decoder, "maximum_syllable_letters");
    // The table generator can change versions. The decoder still consumes
    // one preferred reading for each character in a phrase.
    const auto phrases = string_field(decoder, "phrase_readings");
    if (!json_object_is_type(guided, json_type_boolean) || !json_object_get_boolean(guided) ||
        !json_object_is_type(letters, json_type_int) ||
        json_object_get_int64(letters) != max_syllable_letters ||
        string_field(decoder, "erhua_suffix") != erhua_suffix ||
        string_field(decoder, "punctuation") != ending_punctuation ||
        string_field(decoder, "normalization") != "lowercase, ü to v" ||
        !(phrases == "first reading per character" ||
          phrases.ends_with(", first reading per character"))) {
        die("Unsupported Simplified Pinyin decoding rules");
    }
    const auto costs_match = [](json_object* costs, double attested) {
        return finite_number_field(costs, "default") == 0 &&
               finite_number_field(costs, "attested") == attested &&
               finite_number_field(costs, "rare") == nondefault_cost &&
               json_object_object_length(costs) == 3;
    };
    if (!costs_match(field(decoder, "prefix_costs"), prefix_attested_cost) ||
        !costs_match(field(decoder, "final_costs"), nondefault_cost)) {
        die("Unsupported Simplified Pinyin pronunciation costs");
    }
}
std::vector<std::string> chars(const std::string& s) {
    std::vector<std::string> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        size_t n = c < 128 ? 1 : c < 224 ? 2 : c < 240 ? 3 : 4;
        if (i + n > s.size()) {
            die("Invalid UTF-8 in Chinese model data");
        }
        out.push_back(s.substr(i, n));
        i += n;
    }
    return out;
}
std::vector<std::string> split(const std::string& s, char separator) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string v; std::getline(in, v, separator);) {
        out.push_back(v);
    }
    return out;
}
std::string join(const std::vector<std::string>& v, size_t begin, size_t end,
                 const char* separator = "") {
    std::string out;
    for (size_t i = begin; i < end; ++i) {
        out += (i > begin ? separator : "") + v[i];
    }
    return out;
}
std::string base_sound(std::string s) {
    for (const auto& t : chars("ˊˇˋ˙")) {
        if (s.ends_with(t)) {
            s.resize(s.size() - t.size());
        }
    }
    return s;
}
struct Layer {
    ggml_tensor *n1, *n2, *qkv, *out, *up, *down;
};

struct Geometry {
    int NV = 0;
    // Both supported dense models have eight layers and 64 channels per head.
    // Select the geometry per instance so a smaller Zhuyin pack can coexist
    // with the original Pinyin packs.
    int hidden = 512, heads = 8, ffn = 1408;
    std::size_t token_values() const { return 2 * NL * hidden; }
    std::size_t token_bytes() const { return token_values() * sizeof(float); }

    bool packed_weights = false;
    // Native Q8 uses eight-row tiles. Recycle one tile while searching the
    // entire beam; only the reference decoder needs the original 32-row graph.
    int batch_slots() const { return packed_weights ? native_rows : reference_rows; }
};

struct Weights : Geometry {
    ggml_context* wctx = nullptr;
    ggml_context* floats = nullptr;
    std::map<std::string, ggml_tensor*> expanded;
    gguf_context* g = nullptr;
    ggml_tensor *emb, *pos, *norm;
    Layer L[NL];
    void configure(json_object* architecture, bool traditional) {
        const auto width = json_object_get_int(field(architecture, traditional ? "d" : "d_model"));
        if (width == 320) {
            hidden = 320;
            heads = 5;
            ffn = traditional ? 1024 : 1248;
        }
        if (width != hidden || json_object_get_int(field(architecture, "heads")) != heads ||
            json_object_get_int(field(architecture, "ffn")) != ffn ||
            json_object_get_int(field(architecture, "layers")) != NL) {
            die("Unsupported Chinese model architecture");
        }
    }

    // Each optional group owns its backend metadata until after all graphs stop.
    struct PackedGroup {
        ggml_context* context = nullptr;
        ggml_backend_buffer_t buffer = nullptr;
        std::vector<ggml_tensor*> weights;
        ~PackedGroup() {
            if (buffer) {
                ggml_backend_buffer_free(buffer);
            }
            if (context) {
                ggml_free(context);
            }
        }
    };
    std::unique_ptr<PackedGroup> packed_ffn, packed_attention, packed_head;

    std::unique_ptr<PackedGroup> repack(ggml_backend_buffer_type_t type,
                                        std::span<ggml_tensor* const> sources) {
        for (auto* source : sources) {
            if (source->type != GGML_TYPE_Q8_0) {
                return {};
            }
        }
        try {
            auto group = std::make_unique<PackedGroup>();
            group->context = ggml_init({ggml_tensor_overhead() * (sources.size() + 8), nullptr, true});
            if (!group->context) {
                return {};
            }
            for (auto* source : sources) {
                const auto rows = source->ne[1];
                group->weights.push_back(
                    ggml_new_tensor_2d(group->context, source->type, source->ne[0], rows));
            }
            group->buffer = ggml_backend_alloc_ctx_tensors_from_buft(group->context, type);
            if (!group->buffer) {
                return {};
            }
            for (auto* weight : group->weights) {
                if (!weight->extra) {
                    return {};
                }
            }
            for (size_t i = 0; i < sources.size(); ++i) {
                auto* source = sources[i];
                auto* weight = group->weights[i];
                ggml_backend_tensor_set(weight, source->data, 0, ggml_nbytes(source));
            }
            return group;
        } catch (const std::bad_alloc&) {
            return {}; // Independent groups retain their original-tensor fallback.
        }
    }
    void init_packed_weights() {
        if (!packed_weights || !ggml_cpu_has_neon() || !ggml_cpu_has_matmul_int8()) {
            return;
        }
        auto registry = ggml_backend_cpu_reg();
        if (!registry || ggml_backend_reg_dev_count(registry) == 0) {
            return;
        }
        auto extras = reinterpret_cast<ggml_backend_dev_get_extra_bufts_t>(
            ggml_backend_reg_get_proc_address(registry, "ggml_backend_dev_get_extra_bufts"));
        if (!extras) {
            return;
        }
        ggml_backend_buffer_type_t type = nullptr;
        for (auto types = extras(ggml_backend_reg_dev_get(registry, 0)); types && *types; ++types) {
            if (std::string_view(ggml_backend_buft_name(*types)) == "CPU_REPACK") {
                type = *types;
                break;
            }
        }
        if (!type) {
            return;
        }
        std::array<ggml_tensor*, 2 * NL> ffn{}, attention{};
        for (int l = 0; l < NL; ++l) {
            ffn[2 * l] = L[l].up;
            ffn[2 * l + 1] = L[l].down;
            attention[2 * l] = L[l].qkv;
            attention[2 * l + 1] = L[l].out;
        }
        const std::array<ggml_tensor*, 1> head{emb};
        packed_ffn = repack(type, ffn);
        packed_attention = repack(type, attention);
        // Keep the original projection for the 6,513-entry Simplified vocabulary.
        // Padding to the four-row kernel changes the rounding of real logits.
        if (emb->ne[1] % 4 == 0) {
            packed_head = repack(type, head);
        }
    }

    ggml_tensor* get(const char* name) {
        ggml_tensor* t = ggml_get_tensor(wctx, name);
        if (!t) {
            die(std::string("missing tensor ") + name);
        }

        if (packed_weights) {
            return t;
        }
        if (auto found = expanded.find(name); found != expanded.end()) {
            return found->second;
        }
        auto* result = ggml_new_tensor(floats, GGML_TYPE_F32, ggml_n_dims(t), t->ne);
        const auto* traits = ggml_get_type_traits(t->type);
        if (t->type != GGML_TYPE_F32 && (!traits || !traits->to_float)) {
            die("Unsupported Chinese weight precision");
        }
        if (t->type == GGML_TYPE_F32) {
            std::memcpy(result->data, t->data, ggml_nbytes(t));
        } else {
            traits->to_float(t->data, static_cast<float*>(result->data), ggml_nelements(t));
        }
        expanded[name] = result;
        return result;
    }

    void load(const std::string& path, bool packed) {
        packed_weights = packed;
        gguf_init_params gp{false, &wctx};
        g = gguf_init_from_file(path.c_str(), gp);
        if (!g) {
            die("cannot load " + path);
        }
        if (gguf_get_n_tensors(g) != 3 + 6 * NL) {
            die("Chinese model tensor count mismatch");
        }
        const auto shape = [&](const std::string& name, int64_t rows, int64_t columns = 1) {
            auto* t = ggml_get_tensor(wctx, name.c_str());
            if (!t || t->ne[0] != rows || t->ne[1] != columns || t->ne[2] != 1 || t->ne[3] != 1 ||
                (t->type != GGML_TYPE_F32 && t->type != GGML_TYPE_Q8_0)) {
                die("Chinese model tensor shape or precision mismatch");
            }
        };
        auto* embedding = ggml_get_tensor(wctx, "emb.weight");
        if (!embedding || (embedding->ne[1] != 6513 && embedding->ne[1] != 12000)) {
            die("Chinese model vocabulary shape mismatch");
        }
        shape("emb.weight", hidden, embedding->ne[1]);
        shape("pos.weight", hidden, MAXPOS);
        shape("norm.weight", hidden);
        for (int l = 0; l < NL; ++l) {
            auto name = "blocks." + std::to_string(l) + ".";
            shape(name + "n1.weight", hidden);
            shape(name + "n2.weight", hidden);
            shape(name + "qkv.weight", hidden, 3 * hidden);
            shape(name + "out.weight", hidden, hidden);
            shape(name + "up.weight", hidden, 2 * ffn);
            shape(name + "down.weight", ffn, hidden);
        }
        // Expand the release quantized values exactly, once. Quantized GGML
        // matmul also quantizes activations; that extra rounding changes close
        // fifth-place candidates relative to the release reference decoder.
        if (!packed_weights) {
            size_t float_bytes = 1024 * 1024;
            for (int64_t i = 0; i < gguf_get_n_tensors(g); ++i) {
                auto* t = ggml_get_tensor(wctx, gguf_get_tensor_name(g, i));
                float_bytes +=
                    static_cast<size_t>(ggml_nelements(t)) * sizeof(float) + ggml_tensor_overhead();
            }
            floats = ggml_init({float_bytes, nullptr, false});
            if (!floats) {
                die("Chinese weight allocation failed");
            }
        }
        emb = get("emb.weight");
        NV = static_cast<int>(emb->ne[1]);
        if (emb->ne[0] != hidden) {
            die("model dimension mismatch");
        }
        pos = get("pos.weight");
        norm = get("norm.weight");
        for (int l = 0; l < NL; ++l) {
            auto n = [&](const char* w) {
                return get(("blocks." + std::to_string(l) + "." + w).c_str());
            };
            L[l] = {n("n1.weight"),  n("n2.weight"), n("qkv.weight"),
                    n("out.weight"), n("up.weight"), n("down.weight")};
        }

        if (pos->ne[0] != hidden || pos->ne[1] != MAXPOS || norm->ne[0] != hidden) {
            die("model position or normalization shape mismatch");
        }
        if (!packed_weights) {
            ggml_free(wctx);
            wctx = nullptr;
            gguf_free(g);
            g = nullptr;
        }
    }

    ~Weights() {
        if (wctx) {
            ggml_free(wctx);
        }
        if (floats) {
            ggml_free(floats);
        }
        if (g) {
            gguf_free(g);
        }
    }
};

// Graph allocators may annotate tensor headers. Each runtime owns its
// descriptors, graph, thread pool and KV scratch. Only the verified tensor
// storage and the optional repacked buffers are shared across profiles.
struct Model : Geometry {
    std::deque<ggml_tensor> headers;
    ggml_tensor *emb, *pos, *norm;
    Layer L[NL];
    std::vector<ggml_tensor*> packed_ffn, packed_attention, packed_head;

    // per-beam caches [HD, MAXPOS, heads, BEAM]
    ggml_context* cctx = nullptr;
    ggml_tensor *K[NL], *V[NL];
    int filled_prefix_slots = 1;

    ggml_gallocr_t galloc = nullptr;
    ggml_threadpool* pool = nullptr;
    int threads = 1;
    std::vector<uint8_t> work;
    std::vector<uint8_t> meta; // graph metadata (tensor structs), no data

    explicit Model(const Weights& weights) : Geometry(weights) {
        auto local = [&](ggml_tensor* tensor) { return &headers.emplace_back(*tensor); };
        emb = local(weights.emb);
        pos = local(weights.pos);
        norm = local(weights.norm);
        for (int i = 0; i < NL; ++i) {
            const auto& layer = weights.L[i];
            L[i] = {local(layer.n1),  local(layer.n2), local(layer.qkv),
                    local(layer.out), local(layer.up), local(layer.down)};
        }
        const auto bind = [&](const auto& group, auto& destination) {
            if (group) {
                for (auto* tensor : group->weights) {
                    destination.push_back(local(tensor));
                }
            }
        };
        bind(weights.packed_ffn, packed_ffn);
        bind(weights.packed_attention, packed_attention);
        bind(weights.packed_head, packed_head);
    }

    void init(ggml_type cache_type, int n_threads) {
        ggml_init_params cp{2 * NL *
                                (ggml_row_size(cache_type, HD) * MAXPOS * heads * batch_slots() + 1024),
                            nullptr, false};
        cctx = ggml_init(cp);
        if (!cctx) {
            die("Chinese cache allocation failed");
        }
        for (int l = 0; l < NL; ++l) {
            K[l] = ggml_new_tensor_4d(cctx, cache_type, HD, MAXPOS, heads, batch_slots());
            V[l] = ggml_new_tensor_4d(cctx, cache_type, HD, MAXPOS, heads, batch_slots());
        }
        threads = n_threads;
        galloc = ggml_gallocr_new(ggml_backend_cpu_buffer_type());
        if (!galloc) {
            die("Chinese graph allocator unavailable");
        }
        ggml_threadpool_params tp = ggml_threadpool_params_default(n_threads);
        tp.poll = 0; // sleep between graphs instead of spinning, as an idle keyboard should
        pool = ggml_threadpool_new(&tp);
        if (!pool) {
            die("Chinese CPU thread pool unavailable");
        }
        meta.resize(ggml_tensor_overhead() * 2048 + ggml_graph_overhead_custom(4096, false));
    }

    ~Model() {
        if (pool) {
            ggml_threadpool_free(pool);
        }
        if (galloc) {
            ggml_gallocr_free(galloc);
        }
        if (cctx) {
            ggml_free(cctx);
        }
    }
    // Runs n_tok new tokens for each of nb beams at positions p0.., writing their keys/values into the
    // caches; returns log probabilities of the next character after the last position, [nb][NV].
    void forward(const std::vector<int32_t>& tokens, int n_tok, int nb, int p0,
                 std::vector<std::vector<float>>& out) {
        if (n_tok < 1 || nb < 1 || nb > batch_slots() || p0 < 0 || p0 + n_tok > MAXPOS) {
            die("model window exceeded");
        }
        ggml_init_params ip{meta.size(), meta.data(), true};
        std::unique_ptr<ggml_context, decltype(&ggml_free)> owner(ggml_init(ip), ggml_free);
        auto* ctx = owner.get();
        if (!ctx) {
            die("Chinese inference allocation failed");
        }
        ggml_cgraph* gf = ggml_new_graph_custom(ctx, 4096, false);
        ggml_tensor* inp = ggml_new_tensor_1d(ctx, GGML_TYPE_I32, n_tok * nb);
        ggml_set_input(inp);
        ggml_tensor* pid = ggml_new_tensor_1d(ctx, GGML_TYPE_I32, n_tok);
        ggml_set_input(pid);
        ggml_tensor* x = ggml_reshape_3d(ctx, ggml_get_rows(ctx, emb, inp), hidden, n_tok, nb);
        x = ggml_add(ctx, x, ggml_get_rows(ctx, pos, pid));
        const int Lk = p0 + n_tok;
        // One additive causal mask broadcasts across all heads and beams in
        // every layer. A single new token can already see the entire cache.
        ggml_tensor* mask = nullptr;
        if (n_tok > 1) {
            mask = ggml_new_tensor_2d(ctx, GGML_TYPE_F32, Lk, n_tok);
            ggml_set_input(mask);
        }
        for (int l = 0; l < NL; ++l) {
            const Layer& w = L[l];
            ggml_tensor* h = ggml_mul(ctx, ggml_rms_norm(ctx, x, EPS), w.n1);
            // Flatten token and beam axes for the weight projections. Keeping
            // the beam axis broadcast would run separate matrix-vector products.
            auto projection = [&](ggml_tensor* weight, ggml_tensor* value, int width) {
                auto* flat = ggml_reshape_2d(ctx, value, value->ne[0], n_tok * nb);
                return ggml_reshape_3d(ctx, ggml_mul_mat(ctx, weight, flat), width, n_tok, nb);
            };
            const bool tiled = n_tok == 1 && nb == native_rows;
            ggml_tensor* qkv = projection(
                tiled && !packed_attention.empty() ? packed_attention[2 * l] : w.qkv, h, 3 * hidden);
            auto part = [&](int i) {
                return ggml_permute(ctx,
                                    ggml_view_4d(ctx, qkv, HD, heads, n_tok, nb, HD * sizeof(float),
                                                 qkv->nb[1], qkv->nb[2], i * hidden * sizeof(float)),
                                    0, 2, 1, 3); // [HD, n_tok, heads, nb]
            };
            ggml_tensor* q = ggml_cont(ctx, part(0));
            auto slot = [&](ggml_tensor* c, int len, size_t first) {
                return ggml_view_4d(ctx, c, HD, len, heads, nb, c->nb[1], c->nb[2], c->nb[3],
                                    first * c->nb[1]);
            };
            // Cache writes are expanded first so they run before the attention reads below.
            ggml_build_forward_expand(gf, ggml_cpy(ctx, part(1), slot(K[l], n_tok, p0)));
            ggml_build_forward_expand(gf, ggml_cpy(ctx, part(2), slot(V[l], n_tok, p0)));
            ggml_tensor* kq = ggml_mul_mat(ctx, slot(K[l], Lk, 0), q); // [Lk, n_tok, heads, nb]
            kq = ggml_soft_max_ext(ctx, kq, mask, 1.0f / std::sqrt(float(HD)), 0.0f);
            ggml_tensor* vt =
                ggml_cont(ctx, ggml_permute(ctx, slot(V[l], Lk, 0), 1, 0, 2, 3)); // [Lk, HD, heads, nb]
            ggml_tensor* att = ggml_mul_mat(ctx, vt, kq); // [HD, n_tok, heads, nb]
            att = ggml_reshape_3d(ctx, ggml_cont(ctx, ggml_permute(ctx, att, 0, 2, 1, 3)), hidden, n_tok,
                                  nb);
            x = ggml_add(
                ctx, x,
                projection(tiled && !packed_attention.empty() ? packed_attention[2 * l + 1] : w.out, att,
                           hidden));
            const bool use_packed_ffn = tiled && !packed_ffn.empty();
            ggml_tensor* up = projection(use_packed_ffn ? packed_ffn[2 * l] : w.up,
                                         ggml_mul(ctx, ggml_rms_norm(ctx, x, EPS), w.n2), 2 * ffn);
            ggml_tensor* gate =
                ggml_cont(ctx, ggml_view_3d(ctx, up, ffn, n_tok, nb, up->nb[1], up->nb[2], 0));
            ggml_tensor* val = ggml_cont(
                ctx, ggml_view_3d(ctx, up, ffn, n_tok, nb, up->nb[1], up->nb[2], ffn * sizeof(float)));
            x = ggml_add(ctx, x,
                         projection(use_packed_ffn ? packed_ffn[2 * l + 1] : w.down,
                                    ggml_mul(ctx, ggml_silu(ctx, gate), val), hidden));
        }
        ggml_tensor* last =
            ggml_cont(ctx, ggml_view_2d(ctx, x, hidden, nb, x->nb[2], (n_tok - 1) * x->nb[1]));
        const bool tiled_head = n_tok == 1 && nb == native_rows && !packed_head.empty();
        ggml_tensor* logits = ggml_mul_mat(ctx, tiled_head ? packed_head[0] : emb,
                                           ggml_mul(ctx, ggml_rms_norm(ctx, last, EPS), norm));
        ggml_set_output(logits);
        ggml_build_forward_expand(gf, logits);
        if (!ggml_gallocr_alloc_graph(galloc, gf)) {
            die("graph allocation failed");
        }
        std::memcpy(inp->data, tokens.data(), tokens.size() * sizeof(int32_t));
        for (int i = 0; i < n_tok; ++i) {
            static_cast<int32_t*>(pid->data)[i] = p0 + i;
            if (mask) {
                // Row i sees the cached prefix, the earlier tokens and itself.
                auto* row = static_cast<float*>(mask->data) + i * Lk;
                std::fill(row, row + p0 + i + 1, 0.0f);
                std::fill(row + p0 + i + 1, row + Lk, -std::numeric_limits<float>::infinity());
            }
        }
        ggml_cplan plan = ggml_graph_plan(gf, threads, pool);
        if (plan.work_size > work.size()) {
            work.resize(plan.work_size);
        }
        plan.work_data = work.data();
        if (ggml_graph_compute(gf, &plan) != GGML_STATUS_SUCCESS) {
            die("compute failed");
        }
        out.resize(nb);
        const float* lg = static_cast<const float*>(logits->data);
        for (int b = 0; b < nb; ++b) { // log softmax
            const float* row = lg + size_t(b) * NV;
            const float mx = *std::max_element(row, row + NV);
            double sum = 0;
            for (int v = 0; v < NV; ++v) {
                sum += std::exp(double(row[v] - mx));
            }
            const float lse = mx + float(std::log(sum));
            out[b].resize(NV);
            for (int v = 0; v < NV; ++v) {
                out[b][v] = row[v] - lse;
            }
        }
    }

    // Prefill writes slot zero. Other slots keep that prefix while token rows
    // change. Copy it once per used slot; a new prefill restarts the count.
    void fill_prefix_slots(int slots, int length) {
        if (slots <= filled_prefix_slots) {
            return;
        }
        for (int l = 0; l < NL; ++l) {
            for (ggml_tensor* cache : {K[l], V[l]}) {
                auto* base = static_cast<char*>(cache->data);
                const size_t bytes = length * cache->nb[1];
                for (int i = filled_prefix_slots; i < slots; ++i) {
                    for (int h = 0; h < heads; ++h) {
                        auto* source = base + h * cache->nb[2];
                        std::memcpy(source + i * cache->nb[3], source, bytes);
                    }
                }
            }
        }
        filled_prefix_slots = slots;
    }
};

// Each hypothesis owns just its emitted token's cache. Ancestors are shared;
// hypotheses at different Pinyin endpoints can have different token depths.
// A cached row shares only the immutable per-token values, never the ancestry
// of the particular path that first computed them.
using TokenValues = std::shared_ptr<const float[]>;
struct TokenKV {
    std::shared_ptr<TokenKV> parent;
    TokenValues data;
};
template <class Value> void copy_slot(Model& model, int row, int p, Value* values) {
    for (int l = 0; l < NL; ++l) {
        for (int side = 0; side < 2; ++side) {
            auto* tensor = side ? model.V[l] : model.K[l];
            auto* backing = static_cast<char*>(tensor->data) + tensor->nb[3] * row + tensor->nb[1] * p;
            for (int h = 0; h < model.heads; ++h) {
                auto* saved = values + (2 * l + side) * model.hidden + h * HD;
                char* live = backing + h * tensor->nb[2];
                if constexpr (std::is_const_v<Value>) {
                    std::memcpy(live, saved, HD * sizeof(float));
                } else {
                    std::memcpy(saved, live, HD * sizeof(float));
                }
            }
        }
    }
}
struct Hypothesis {
    std::string text;
    double guided{}, raw{};
    int token = BOS, depth = 0;
    std::shared_ptr<TokenKV> parent;
    std::vector<std::string> sounds;
};
bool better(const Hypothesis& a, const Hypothesis& b) {
    return a.guided != b.guided ? a.guided > b.guided : a.text < b.text;
}
struct Option {
    std::string text;
    int token;
    double penalty = 0;
};
struct Arc {
    int end;
    std::string sound;
    std::vector<Option> options;
    bool suffix = false;
};
// Pinyin and Zhuyin stay separate from key mapping. These are the standard
// Hanyu Pinyin spellings of Taiwan's toneless Zhuyin syllables.
std::string pinyin_sound(std::string s) {
    if (s.empty()) {
        return {};
    }
    static const std::map<std::string, std::string> initials = {
        {"zh", "ㄓ"}, {"ch", "ㄔ"}, {"sh", "ㄕ"}, {"b", "ㄅ"}, {"p", "ㄆ"}, {"m", "ㄇ"}, {"f", "ㄈ"},
        {"d", "ㄉ"},  {"t", "ㄊ"},  {"n", "ㄋ"},  {"l", "ㄌ"}, {"g", "ㄍ"}, {"k", "ㄎ"}, {"h", "ㄏ"},
        {"j", "ㄐ"},  {"q", "ㄑ"},  {"x", "ㄒ"},  {"r", "ㄖ"}, {"z", "ㄗ"}, {"c", "ㄘ"}, {"s", "ㄙ"}};
    static const std::map<std::string, std::string> finals = {
        {"a", "ㄚ"},      {"o", "ㄛ"},     {"e", "ㄜ"},      {"eh", "ㄝ"},    {"ai", "ㄞ"},
        {"ei", "ㄟ"},     {"ao", "ㄠ"},    {"ou", "ㄡ"},     {"an", "ㄢ"},    {"en", "ㄣ"},
        {"ang", "ㄤ"},    {"eng", "ㄥ"},   {"er", "ㄦ"},     {"i", "ㄧ"},     {"ia", "ㄧㄚ"},
        {"ie", "ㄧㄝ"},   {"iao", "ㄧㄠ"}, {"iu", "ㄧㄡ"},   {"ian", "ㄧㄢ"}, {"in", "ㄧㄣ"},
        {"iang", "ㄧㄤ"}, {"ing", "ㄧㄥ"}, {"iong", "ㄩㄥ"}, {"u", "ㄨ"},     {"ua", "ㄨㄚ"},
        {"uo", "ㄨㄛ"},   {"uai", "ㄨㄞ"}, {"ui", "ㄨㄟ"},   {"uan", "ㄨㄢ"}, {"un", "ㄨㄣ"},
        {"uang", "ㄨㄤ"}, {"ong", "ㄨㄥ"}, {"ueng", "ㄨㄥ"}, {"v", "ㄩ"},     {"ve", "ㄩㄝ"},
        {"van", "ㄩㄢ"},  {"vn", "ㄩㄣ"}};
    if (s[0] == 'y') {
        if (s == "you") {
            s = "iu";
        } else if (s == "yi") {
            s = "i";
        } else if (s == "yin") {
            s = "in";
        } else if (s == "ying") {
            s = "ing";
        } else if (s == "yu") {
            s = "v";
        } else if (s == "yue") {
            s = "ve";
        } else if (s == "yuan") {
            s = "van";
        } else if (s == "yun") {
            s = "vn";
        } else if (s == "yong") {
            s = "iong";
        } else {
            s = "i" + s.substr(1);
        }
    } else if (s[0] == 'w') {
        if (s == "wu") {
            s = "u";
        } else if (s == "wei") {
            s = "ui";
        } else if (s == "wen") {
            s = "un";
        } else {
            s = "u" + s.substr(1);
        }
    }
    std::string initial;
    for (const auto& [letters, sound] : initials) {
        if (s.starts_with(letters) && letters.size() > initial.size()) {
            initial = letters;
        }
    }
    std::string tail = s.substr(initial.size());
    if ((initial == "j" || initial == "q" || initial == "x") && tail.starts_with('u')) {
        tail[0] = 'v';
    }
    if (tail == "ue") {
        tail = "ve";
    }
    if (tail == "i" && (initial == "zh" || initial == "ch" || initial == "sh" || initial == "r" ||
                        initial == "z" || initial == "c" || initial == "s")) {
        tail.clear();
    }
    const auto f = finals.find(tail);
    if (!tail.empty() && f == finals.end()) {
        return {};
    }
    return (initial.empty() ? "" : initials.at(initial)) + (tail.empty() ? "" : f->second);
}
struct ReadingTable {
    using Scores = std::map<std::string, double>;
    struct WordReading {
        std::string word, sound;
        double score, mass{};
    };
    // Most words have a single reading. Keep each word's entries consecutive;
    // its first entry holds the summed probability used by the tone channel.
    std::vector<WordReading> words;
    std::map<std::string, Scores> singles, by_base;
    Scores strongest;
    void load(const std::filesystem::path& path) {
        std::ifstream in(path);
        if (!in) {
            die("Chinese reading table unavailable");
        }
        for (std::string line; std::getline(in, line);) {
            std::istringstream row(line);
            std::string sound, text;
            double score;
            if (!(row >> sound >> text >> score) || sound.starts_with('#') || sound.starts_with('_')) {
                continue;
            }
            const auto sounds = split(sound, '-');
            if (sounds.size() != chars(text).size() || sounds.empty() || sounds.size() > MAX_SPAN) {
                continue;
            }
            words.push_back({std::move(text), std::move(sound), score});
        }
        std::sort(words.begin(), words.end(), [](const WordReading& a, const WordReading& b) {
            if (a.word != b.word) {
                return a.word < b.word;
            }
            return a.sound != b.sound ? a.sound < b.sound : a.score > b.score;
        });
        words.erase(std::unique(words.begin(), words.end(),
                                [](const WordReading& a, const WordReading& b) {
                                    return a.word == b.word && a.sound == b.sound;
                                }),
                    words.end());
        // The same sound can occur more than once in the source. Sorting
        // retained its highest score and preserves summation in sound order.
        for (auto first = words.begin(); first != words.end();) {
            const bool single = first->sound.find('-') == std::string::npos;
            double best = first->score;
            auto it = first;
            do {
                first->mass += std::pow(10., it->score);
                if (single) {
                    best = std::max(best, it->score);
                    singles[it->sound][it->word] = it->score;
                    auto& bases = by_base[base_sound(it->sound)];
                    auto [known, added] = bases.try_emplace(it->word, it->score);
                    if (!added) {
                        known->second = std::max(known->second, it->score);
                    }
                }
                ++it;
            } while (it != words.end() && it->word == first->word);
            if (single) {
                strongest.emplace(first->word, best);
            }
            first = it;
        }
    }
    double evidence(const std::string& text, const std::vector<std::string>& sounds, double reading,
                    double channel, bool toneless = false) const {
        const auto letters = chars(text);
        const size_t n = letters.size();
        if (n != sounds.size()) {
            return -30.;
        }
        const double inf = std::numeric_limits<double>::infinity();
        std::vector<double> phrase(n + 1, -inf), cost(n + 1, inf), constrained(n + 1), total(n + 1);
        phrase[0] = cost[0] = 0;
        constrained[0] = total[0] = 1;
        for (size_t j = 1; j <= n; ++j) {
            double penalty = 0;
            if (!toneless) {
                const auto s = singles.find(sounds[j - 1]);
                if (s != singles.end()) {
                    if (auto c = s->second.find(letters[j - 1]); c != s->second.end()) {
                        penalty =
                            std::min(3., std::log(10.) * (strongest.at(letters[j - 1]) - c->second));
                    }
                }
            }
            cost[j] = cost[j - 1] + penalty;
            for (size_t i = j > MAX_SPAN ? j - MAX_SPAN : 0; i < j; ++i) {
                const auto word = join(letters, i, j);
                const auto entry = std::lower_bound(
                    words.begin(), words.end(), word,
                    [](const WordReading& a, const std::string& key) { return a.word < key; });
                if (entry == words.end() || entry->word != word) {
                    if (channel && j - i == 1) {
                        constrained[j] += constrained[i] * 1e-9;
                        total[j] += total[i] * 1e-9;
                    }
                    continue;
                }
                double score = -inf;
                const auto key = join(sounds, i, j, "-");
                for (auto it = entry; it != words.end() && it->word == word; ++it) {
                    if (toneless) {
                        auto units = split(it->sound, '-');
                        bool matches = units.size() == j - i;
                        for (size_t k = 0; matches && k < units.size(); ++k) {
                            matches = base_sound(units[k]) == sounds[i + k];
                        }
                        if (matches) {
                            score = std::max(score, it->score);
                        }
                    } else if (it->sound == key) {
                        score = it->score;
                        break;
                    }
                }
                if (channel) {
                    total[j] += total[i] * entry->mass;
                }
                if (std::isfinite(score)) {
                    phrase[j] = std::max(phrase[j], phrase[i] + score);
                    if (j - i > 1) {
                        cost[j] = std::min(cost[j], cost[i]);
                    }
                    if (channel) {
                        constrained[j] += constrained[i] * std::pow(10., score);
                    }
                }
            }
            if (channel && total[j] > 0 && total[j] < 1e-140) {
                for (size_t i = j >= MAX_SPAN ? j - MAX_SPAN + 1 : 0; i <= j; ++i) {
                    constrained[i] *= 1e100;
                    total[i] *= 1e100;
                }
            }
        }
        double likelihood =
            channel && total[n] > 0
                ? std::min(12., -std::log(std::max(1e-15, std::min(1., constrained[n] / total[n]))))
                : 0;
        return .5 * (std::isfinite(phrase[n]) ? phrase[n] : -60.) - reading * cost[n] -
               channel * likelihood;
    }
};
using Lattice = std::vector<std::map<std::string, Hypothesis>>;
using Scores = std::shared_ptr<const std::vector<float>>;

// A new letter can change reachability before the last complete syllable.
// Track every arc before the cut, including those ending beyond it. The model
// owns immutable option lists keyed by spelling and suffix type.
struct PinyinArc {
    int start, end, remaining;
    std::string sound;
    bool suffix;
    bool operator==(const PinyinArc&) const = default;
};
struct PinyinCheckpoint {
    int cut{};
    std::vector<PinyinArc> graph;
    Lattice pending;
    std::size_t bytes{};
};

// A session contains only one composition's reusable LM rows. Model graph
// scratch is shared under State::mutex; personal memo ownership is not.
struct PinyinCache {
    static constexpr std::size_t budget = 32u * 1024u * 1024u;
    static constexpr std::size_t zhuyin_frontier_budget = 32u * 1024u * 1024u;
    struct Row {
        Scores scores;
        TokenValues kv;
        std::list<std::string>::iterator order;
        std::size_t charge{};
    };
    std::map<std::string, Row> rows;
    std::list<std::string> order;
    std::vector<int32_t> head;
    std::vector<std::vector<float>> root;
    std::size_t bytes{};
    // Zhuyin retains its latest fitting pre-rerank beam and the unique immutable
    // KV ancestors it needs. It never also retains row memo entries.
    std::vector<Hypothesis> frontier;
    std::vector<std::string> frontier_sounds;
    std::string frontier_context;
    std::size_t frontier_charge{};
    PinyinCheckpoint pinyin;
    // Intrusive retirement avoids allocating a queue node on a cancel path.
    std::shared_ptr<PinyinCache> retired_owner;
    PinyinCache* retired_next{};
};
class RetiredPinyinCaches {
  public:
    RetiredPinyinCaches() : thread_([this] { run(); }) {}
    ~RetiredPinyinCaches() {
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }
    void retire(std::shared_ptr<PinyinCache> value) noexcept {
        if (!value) {
            return;
        }
        auto* node = value.get();
        node->retired_owner = std::move(value);
        {
            std::lock_guard lock(mutex_);
            if (tail_) {
                tail_->retired_next = node;
            } else {
                head_ = node;
            }
            tail_ = node;
        }
        wake_.notify_one();
    }

  private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return closing_ || head_; });
            if (!head_) {
                if (closing_) {
                    return;
                }
                continue;
            }
            auto* node = head_;
            head_ = node->retired_next;
            if (!head_) {
                tail_ = nullptr;
            }
            auto release = std::move(node->retired_owner);
            lock.unlock();
            release.reset();
            lock.lock();
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    PinyinCache *head_{}, *tail_{};
    bool closing_{};
    std::thread thread_;
};
RetiredPinyinCaches& retired_pinyin_caches() {
    static RetiredPinyinCaches retired;
    return retired;
}
std::uint64_t next_model_owner() {
    static std::atomic<std::uint64_t> owner{0};
    return ++owner;
}
} // namespace
struct ChineseModel::Session::State {
    explicit State(std::uint64_t model) : owner(model) {}
    const std::uint64_t owner;
    mutable std::mutex mutex;
    std::atomic<std::uint64_t> epoch{0};
    bool enabled = true;
    std::shared_ptr<PinyinCache> cache;
    std::atomic<std::size_t> bytes{0}, rows{0}, hits{0}, misses{0};
    std::atomic<std::size_t> frontier_depth{0}, frontier_hits{0};
};
ChineseModel::Session::Session(std::uint64_t owner) : state_(std::make_unique<State>(owner)) {
    (void)retired_pinyin_caches(); // Start cleanup before the first cancellation.
}
ChineseModel::Session::~Session() {
    invalidate();
}
void ChineseModel::Session::invalidate() noexcept {
    std::shared_ptr<PinyinCache> old;
    {
        std::lock_guard lock(state_->mutex);
        ++state_->epoch;
        old = std::exchange(state_->cache, {});
        state_->bytes = state_->rows = state_->hits = state_->misses = 0;
        state_->frontier_depth = state_->frontier_hits = 0;
    }
    retired_pinyin_caches().retire(std::move(old));
}
void ChineseModel::Session::set_enabled(bool enabled) noexcept {
    std::shared_ptr<PinyinCache> old;
    {
        std::lock_guard lock(state_->mutex);
        if (state_->enabled == enabled) {
            return;
        }
        state_->enabled = enabled;
        ++state_->epoch;
        old = std::exchange(state_->cache, {});
        state_->bytes = state_->rows = state_->hits = state_->misses = 0;
        state_->frontier_depth = state_->frontier_hits = 0;
    }
    retired_pinyin_caches().retire(std::move(old));
}
ChineseModel::Session::Stats ChineseModel::Session::stats() const noexcept {
    return {state_->bytes.load(),  state_->rows.load(),           state_->hits.load(),
            state_->misses.load(), state_->frontier_depth.load(), state_->frontier_hits.load()};
}
namespace {
struct Pack {
    Weights model;
    int beam;
    double boundary = .33, reading = 1, channel = .5;
    std::map<std::string, int> vocab;
    std::map<std::string, std::vector<Option>> syllables;
    std::map<std::string, std::string> defaults;
    std::map<std::string, std::set<std::string>> attested, extra, readings;
    std::map<std::string, std::vector<std::string>> phrases;
    ReadingTable table;
    std::vector<int> punctuation;

    Pack(const std::filesystem::path& directory, const Json& metadata, bool tw, bool packed) {
        verify_assets(directory, metadata.get());
        auto vocabulary = json_file(directory / string_field(metadata.get(), "vocabulary"));
        std::set<int> identifiers;
        json_object_object_foreach(vocabulary.get(), key, value) {
            if (!json_object_is_type(value, json_type_int)) {
                die("Invalid Chinese vocabulary id");
            }
            const auto id = json_object_get_int(value);
            if (id < 0 || id >= json_object_object_length(vocabulary.get()) ||
                !identifiers.insert(id).second) {
                die("Chinese vocabulary ids are not unique and bounded");
            }
            vocab[key] = id;
        }
        if (vocab.size() != (tw ? 12000 : 6513)) {
            die("Chinese vocabulary size mismatch");
        }
        if (!vocab.contains("<s>") || vocab.at("<s>") != BOS || !vocab.contains("<unk>") ||
            vocab.at("<unk>") != UNK) {
            die("Chinese vocabulary special tokens mismatch");
        }
        auto settings = json_file(directory / string_field(metadata.get(), "settings"));
        // The Simplified pack declares the history budget. Traditional v1
        // uses the same limit implicitly. Never rank with more history than
        // the release allows, even if the pack is otherwise well formed.
        json_object* context = nullptr;
        const bool declared = json_object_object_get_ex(settings.get(), "context", &context);
        if ((!tw && !declared) ||
            (declared && (!json_object_is_type(context, json_type_int) ||
                          json_object_get_int64(context) != ChineseModel::context_limit))) {
            die("Unsupported Chinese context limit");
        }
        model.configure(field(settings.get(), "architecture"), tw);
        auto* decoder = field(settings.get(), "decoder");
        if (!tw) {
            validate_simplified_decoder(decoder);
        }
        auto* beam_setting = field(decoder, "beam");
        auto* width = field(settings.get(), "width");
        beam = json_object_get_int(beam_setting);
        if (!json_object_is_type(beam_setting, json_type_int) || beam < 1 || beam > BEAM ||
            !json_object_is_type(width, json_type_int) || json_object_get_int(width) != 64) {
            die("Unsupported Chinese decoder settings");
        }
        boundary = finite_number_field(decoder, tw ? "boundary" : "boundary_weight");
        if (boundary < 0 || boundary > 1) {
            die("Unsupported Chinese boundary weight");
        }
        for (const auto& c : chars(ending_punctuation)) {
            if (vocab.contains(c)) {
                punctuation.push_back(vocab.at(c));
            }
        }
        if (tw) {
            reading = finite_number_field(decoder, "reading");
            channel = finite_number_field(decoder, "channel");
            table.load(directory / string_field(metadata.get(), "reading_table"));
            // Build toneless Pinyin arcs from the very same Taiwan readings.
            const std::string alphabet = "abcdefghijklmnopqrstuvwxyz";
            // Enumerate conventional initials/finals, retaining only table syllables.
            for (const std::string initial :
                 {"",  "b", "p", "m",  "f",  "d",  "t", "n", "l", "g", "k", "h",
                  "j", "q", "x", "zh", "ch", "sh", "r", "z", "c", "s", "y", "w"}) {
                for (const std::string final :
                     {"a",   "o",    "e",    "ai",   "ei", "ao", "ou",  "an",  "en",
                      "ang", "eng",  "er",   "i",    "ia", "ie", "iao", "iu",  "ian",
                      "in",  "iang", "ing",  "iong", "u",  "ua", "uo",  "uai", "ui",
                      "uan", "un",   "uang", "ong",  "ue", "v",  "ve",  "van", "vn"}) {
                    auto spelling = initial + final;
                    auto sound = pinyin_sound(spelling);
                    if (sound.empty()) {
                        continue;
                    }
                    auto it = table.by_base.find(sound);
                    if (it == table.by_base.end()) {
                        continue;
                    }
                    for (const auto& [c, s] : it->second) {
                        if (vocab.contains(c)) {
                            syllables[spelling].push_back({c, vocab.at(c), 0});
                        }
                    }
                }
            }
        } else {
            std::ifstream in(directory / string_field(metadata.get(), "reading_table"));
            if (!in) {
                die("Chinese reading table unavailable");
            }
            for (std::string line; std::getline(in, line);) {
                auto tab = line.find('\t');
                if (tab == line.npos) {
                    continue;
                }
                auto s = line.substr(0, tab);
                for (const auto& c : chars(line.substr(tab + 1))) {
                    if (vocab.contains(c)) {
                        syllables[s].push_back({c, vocab.at(c), 0});
                        readings[c].insert(s);
                    }
                }
            }
            auto pronunciation = json_file(directory / "pronunciation.json");
            auto* defs = field(pronunciation.get(), "default");
            if (!json_object_is_type(defs, json_type_object)) {
                die("Invalid Chinese default readings");
            }
            {
                json_object_object_foreach(defs, c, s) {
                    if (!json_object_is_type(s, json_type_string)) {
                        die("Invalid Chinese default reading");
                    }
                    defaults[c] = json_object_get_string(s);
                }
            }
            auto* ats = field(pronunciation.get(), "attested");
            if (!json_object_is_type(ats, json_type_object)) {
                die("Invalid Chinese attested readings");
            }
            {
                json_object_object_foreach(ats, c, a) {
                    if (!json_object_is_type(a, json_type_array)) {
                        die("Invalid Chinese attested reading list");
                    }
                    for (size_t i = 0; i < json_object_array_length(a); ++i) {
                        auto* item = json_object_array_get_idx(a, i);
                        if (!json_object_is_type(item, json_type_string)) {
                            die("Invalid Chinese attested reading");
                        }
                        attested[c].insert(json_object_get_string(item));
                    }
                }
            }
            auto* extras = field(pronunciation.get(), "extra_default");
            if (!json_object_is_type(extras, json_type_array)) {
                die("Invalid Chinese extra readings");
            }
            for (size_t i = 0; i < json_object_array_length(extras); ++i) {
                auto* e = json_object_array_get_idx(extras, i);
                if (!json_object_is_type(e, json_type_array) || json_object_array_length(e) != 2 ||
                    !json_object_is_type(json_object_array_get_idx(e, 0), json_type_string) ||
                    !json_object_is_type(json_object_array_get_idx(e, 1), json_type_string)) {
                    die("Invalid Chinese extra reading");
                }
                extra[json_object_get_string(json_object_array_get_idx(e, 0))].insert(
                    json_object_get_string(json_object_array_get_idx(e, 1)));
            }
            auto* ps = field(pronunciation.get(), "phrases");
            if (!json_object_is_type(ps, json_type_object)) {
                die("Invalid Chinese phrase readings");
            }
            json_object_object_foreach(ps, w, a) {
                if (!json_object_is_type(a, json_type_array)) {
                    die("Invalid Chinese phrase reading list");
                }
                for (size_t i = 0; i < json_object_array_length(a); ++i) {
                    auto* item = json_object_array_get_idx(a, i);
                    if (!json_object_is_type(item, json_type_string)) {
                        die("Invalid Chinese phrase reading");
                    }
                    phrases[w].push_back(json_object_get_string(item));
                }
            }
            for (auto& [s, options] : syllables) {
                for (auto& o : options) {
                    o.penalty = usual(o.text, s)               ? 0
                                : attested[o.text].contains(s) ? prefix_attested_cost
                                                               : nondefault_cost;
                }
            }
        }
        model.load((directory / string_field(metadata.get(), "weights")).string(), packed);
        model.init_packed_weights();
        if (static_cast<size_t>(model.NV) != vocab.size()) {
            die("Chinese model vocabulary mismatch");
        }
    }
    bool usual(const std::string& c, const std::string& s) const {
        auto d = defaults.find(c);
        auto e = extra.find(c);
        return (d != defaults.end() && d->second == s) || (e != extra.end() && e->second.contains(s));
    }
    double final_cost(const std::string& text, const std::string& spelling) const {
        auto letters = chars(text);
        std::vector<std::string> phrase;
        for (size_t i = 0; i < letters.size();) {
            size_t end = letters.size();
            for (; end > i + 1; --end) {
                auto p = phrases.find(join(letters, i, end));
                if (p != phrases.end()) {
                    phrase.insert(phrase.end(), p->second.begin(), p->second.end());
                    break;
                }
            }
            if (end == i + 1) {
                auto d = defaults.find(letters[i]);
                phrase.push_back(d == defaults.end() ? "" : d->second);
            }
            i = end;
        }
        using Counts = std::pair<int, int>;
        std::map<size_t, Counts> best{{0, {0, 0}}};
        for (size_t j = 0; j < letters.size(); ++j) {
            std::map<size_t, Counts> next;
            auto r = readings.find(letters[j]);
            if (r == readings.end()) {
                return 0;
            }
            auto options = r->second;
            if (letters[j] == "儿" && j > 0) {
                options.insert(erhua_suffix);
            }
            for (const auto& item : best) {
                for (const auto& s : options) {
                    auto pos = item.first;
                    auto cost = item.second;
                    while (pos < spelling.size() && spelling[pos] == '\'') {
                        ++pos;
                    }
                    if (spelling.compare(pos, s.size(), s) != 0) {
                        continue;
                    }
                    auto added = cost;
                    if (!(s == phrase[j] || usual(letters[j], s) ||
                          (letters[j] == "儿" && s == erhua_suffix))) {
                        if (attested.contains(letters[j]) && attested.at(letters[j]).contains(s)) {
                            ++added.second;
                        } else {
                            ++added.first;
                        }
                    }
                    auto end = pos + s.size();
                    auto it = next.find(end);
                    if (it == next.end() || added < it->second) {
                        next[end] = added;
                    }
                }
            }
            best = std::move(next);
        }
        auto n = spelling.size();
        while (n && spelling[n - 1] == '\'') {
            --n;
        }
        auto found = best.find(n);
        return found == best.end() ? 0 : nondefault_cost * (found->second.first + found->second.second);
    }
};
std::shared_ptr<const Pack> load_pack(const std::filesystem::path& path, bool tw, bool packed) {
    // Only a successfully verified pack can populate this weak index. A
    // changed manifest, other directory or different representation is distinct.
    using Key = std::pair<std::filesystem::path, std::string>;
    struct Index {
        std::mutex mutex;
        std::map<Key, std::weak_ptr<const Pack>> packs;
    };
    // Keep unrelated scripts and reference loads off one another's cold path.
    static Index indexes[2][2];
    auto& index = indexes[tw][packed];
    const auto directory = std::filesystem::canonical(path);
    auto metadata = json_file(directory / "model.json");
    Key key{directory, json_object_to_json_string_ext(metadata.get(), JSON_C_TO_STRING_PLAIN)};
    std::lock_guard lock(index.mutex);
    std::erase_if(index.packs, [](const auto& item) { return item.second.expired(); });
    auto& slot = index.packs[key];
    if (auto live = slot.lock()) {
        return live;
    }
    auto pack = std::make_shared<Pack>(directory, metadata, tw, packed);
    slot = pack;
    return pack;
}
} // namespace
struct ChineseModel::State {
    std::mutex mutex;
    std::stop_token stop;
    bool prewarming = false;
    std::size_t prewarm_left = 0;
    bool allow_forward() {
        if (!prewarming) {
            return true;
        }
        if (!prewarm_left) {
            return false;
        }
        --prewarm_left;
        return true;
    }
    bool prefix_valid = true;
    const std::uint64_t owner = next_model_owner();
    const bool fast;
    const bool native_zhuyin;
    const bool cacheable;
    const double cutoff;
    // Set only for the duration of a call holding mutex, never retained by a pack.
    Session::State* session = nullptr;
    std::uint64_t session_epoch{};
    std::shared_ptr<PinyinCache> cache;
    std::weak_ptr<PinyinCache> resident_cache;
    const bool traditional;
    const std::shared_ptr<const Pack> pack;
    const decltype(Pack::vocab)& vocab = pack->vocab;
    const decltype(Pack::syllables)& syllables = pack->syllables;
    const ReadingTable& table = pack->table;
    const int beam = fast ? std::min(pack->beam, 64) : pack->beam;
    Model model;
    struct ScopedSession {
        State& state;
        ScopedSession(State& current, const std::shared_ptr<Session>& composition) : state(current) {
            if (!composition || !state.cacheable) {
                return;
            }
            auto& session = *composition->state_;
            if (session.owner != state.owner) {
                die("Composition cache belongs to another Chinese model");
            }
            std::lock_guard lock(session.mutex);
            // Allocate before binding. An allocation failure cannot leave a
            // half-bound epoch or cache attached to the shared model.
            if (session.enabled && !session.cache) {
                session.cache = std::make_shared<PinyinCache>();
            }
            state.session = &session;
            state.session_epoch = session.epoch.load();
            state.cache = session.enabled ? session.cache : nullptr;
        }
        ~ScopedSession() {
            state.cache.reset();
            state.session = nullptr;
        }
        ScopedSession(const ScopedSession&) = delete;
        ScopedSession& operator=(const ScopedSession&) = delete;
    };
    explicit State(const std::filesystem::path& directory, bool tw, Search search)
        : fast((!tw && search == Search::Fast) || (tw && search == Search::FastTraditionalPinyin)),
          native_zhuyin(tw && search == Search::FrontierZhuyin), cacheable(fast || native_zhuyin),
          cutoff(fast            ? 8.
                 : native_zhuyin ? 12.
                                 : 0.),
          traditional(tw), pack(load_pack(directory, tw, cacheable)), model(pack->model) {
        model.init(GGML_TYPE_F32, 2);
    }
    bool cancelled() const {
        return stop.stop_requested() || (session && session->epoch.load() != session_epoch);
    }
    bool cache_live() const { return cache && !cancelled(); }
    void update_cache_stats() {
        if (!session) {
            return;
        }
        std::lock_guard lock(session->mutex);
        if (cache_live() && session->cache == cache) {
            session->bytes = cache->bytes;
            session->rows = cache->rows.size();
            session->frontier_depth = cache->frontier_sounds.size();
        }
    }
    void discard_frontier() {
        if (!cache || !cache->frontier_charge) {
            return;
        }
        cache->bytes -= cache->frontier_charge;
        cache->frontier_charge = 0;
        // Called only while decoding on the model worker. Field/cancel paths
        // retire the entire owning cache through the off-thread disposer.
        std::vector<Hypothesis>{}.swap(cache->frontier);
        std::vector<std::string>{}.swap(cache->frontier_sounds);
        std::string{}.swap(cache->frontier_context);
        update_cache_stats();
    }
    void remember_frontier(const std::vector<Hypothesis>& candidates,
                           const std::vector<std::string>& sounds, const std::string& context) {
        if (!native_zhuyin || !cache_live()) {
            return;
        }
        const auto base = cache->bytes - cache->frontier_charge;
        auto saved = candidates;
        auto saved_sounds = sounds;
        auto saved_context = context;
        std::size_t charge = 512 + saved.capacity() * sizeof(Hypothesis) +
                             saved_sounds.capacity() * sizeof(std::string) + saved_context.capacity() +
                             1;
        for (const auto& sound : saved_sounds) {
            charge += sound.capacity() + 1;
        }
        std::unordered_set<const TokenKV*> ancestors;
        for (const auto& candidate : saved) {
            charge += candidate.text.capacity() + 1 + candidate.sounds.capacity() * sizeof(std::string);
            for (const auto& sound : candidate.sounds) {
                charge += sound.capacity() + 1;
            }
            for (auto node = candidate.parent; node && ancestors.insert(node.get()).second;
                 node = node->parent) {
                // Include the shared_ptr control block and allocation overhead.
                charge += sizeof(TokenKV) + 72 + model.token_bytes();
            }
            if (base + charge > PinyinCache::zhuyin_frontier_budget) {
                // Replacing the checkpoint must fit alongside the root. Keep
                // the old fitting snapshot on refusal; decode's exact reading,
                // context and epoch checks still govern whether it can be used.
                // Publish the root's current charge even if no snapshot fit.
                update_cache_stats();
                return;
            }
        }
        if (saved.empty()) {
            discard_frontier();
            return;
        }
        {
            std::lock_guard lock(session->mutex);
            if (!cache_live() || session->cache != cache) {
                return;
            }
            cache->frontier.swap(saved);
            cache->frontier_sounds.swap(saved_sounds);
            cache->frontier_context.swap(saved_context);
            cache->frontier_charge = charge;
            cache->bytes = base + charge;
            session->bytes = cache->bytes;
            session->frontier_depth = cache->frontier_sounds.size();
        }
        // The previous frontier in saved is released outside the session lock,
        // so cancellation never waits for destruction of its KV ancestors.
    }
    void evict_rows(std::size_t charge) {
        while (!cache->order.empty() && cache->bytes + charge > PinyinCache::budget) {
            const auto found = cache->rows.find(cache->order.front());
            cache->bytes -= found->second.charge;
            cache->rows.erase(found);
            cache->order.pop_front();
        }
    }
    void remember_row(const Hypothesis& hypothesis, const Scores& scores) {
        if (native_zhuyin || !cache_live() || cache->rows.contains(hypothesis.text)) {
            return;
        }
        const auto charge =
            scores->capacity() * sizeof(float) + model.token_bytes() + 640 + 2 * hypothesis.text.size();
        evict_rows(charge);
        if (cache->bytes + charge > PinyinCache::budget) {
            return;
        }
        cache->order.push_back(hypothesis.text);
        try {
            PinyinCache::Row row{scores, hypothesis.parent->data, std::prev(cache->order.end()), charge};
            cache->rows.emplace(hypothesis.text, std::move(row));
            cache->bytes += charge;
        } catch (...) {
            cache->order.pop_back();
            update_cache_stats();
            throw;
        }
        update_cache_stats();
    }
    void discard_pinyin() {
        cache->bytes -= cache->pinyin.bytes;
        cache->pinyin = {};
        update_cache_stats();
    }
    int resume_pinyin(Lattice& lattice, const std::vector<PinyinArc>& graph) {
        const auto& saved = cache->pinyin;
        if (!saved.cut) {
            return 0;
        }
        const auto finish = std::find_if(graph.begin(), graph.end(),
                                         [&](const auto& arc) { return arc.start >= saved.cut; });
        if (saved.cut + saved.pending.size() > lattice.size() ||
            !std::equal(graph.begin(), finish, saved.graph.begin(), saved.graph.end())) {
            discard_pinyin();
            return 0;
        }
        std::copy(saved.pending.begin(), saved.pending.end(), lattice.begin() + saved.cut);
        std::lock_guard lock(session->mutex);
        if (cache_live() && session->cache == cache) {
            ++session->frontier_hits;
        }
        return saved.cut;
    }
    void remember_pinyin(const Lattice& lattice, const std::vector<PinyinArc>& graph, int cut) {
        // Endpoints reached by earlier arcs are still live even when no arc
        // ends exactly at the cut. Keep all of them before rescoring the tail.
        auto last = lattice.end();
        while (last != lattice.begin() + cut && std::prev(last)->empty()) {
            --last;
        }
        if (last == lattice.begin() + cut) {
            return;
        }
        PinyinCheckpoint saved;
        saved.cut = cut;
        saved.pending.assign(lattice.begin() + cut, last);
        const auto finish = std::find_if(graph.begin(), graph.end(),
                                         [cut](const auto& arc) { return arc.start >= cut; });
        saved.graph.assign(graph.begin(), finish);
        saved.bytes = 1024 + saved.pending.capacity() * sizeof(Lattice::value_type) +
                      saved.graph.capacity() * sizeof(PinyinArc);
        for (const auto& arc : saved.graph) {
            saved.bytes += arc.sound.capacity() + 1;
        }
        std::unordered_set<const TokenKV*> ancestors;
        for (const auto& endpoint : saved.pending) {
            for (const auto& [text, h] : endpoint) {
                saved.bytes += 128 + sizeof(Hypothesis) + text.capacity() + h.text.capacity() +
                               h.sounds.capacity() * sizeof(std::string);
                for (const auto& sound : h.sounds) {
                    saved.bytes += sound.capacity() + 1;
                }
                for (auto node = h.parent; node && ancestors.insert(node.get()).second;
                     node = node->parent) {
                    saved.bytes += sizeof(TokenKV) + 128 + model.token_bytes();
                }
                // Leave at least half the budget available to the row memo.
                if (saved.bytes > PinyinCache::budget / 2) {
                    return;
                }
            }
        }
        discard_pinyin();
        evict_rows(saved.bytes);
        cache->bytes += saved.bytes;
        cache->pinyin = std::move(saved);
        update_cache_stats();
    }
    // A decode owns every cache slot until it returns. The composer serializes
    // model calls, including previews, so no request can observe another's KV.
    std::vector<Scores> predict(std::vector<Hypothesis>& active, const std::vector<int32_t>& head,
                                const std::vector<std::vector<float>>& root) {
        std::vector<Scores> scores(active.size());
        std::map<int, std::vector<int>> batches;
        for (size_t i = 0; i < active.size(); ++i) {
            auto& h = active[i];
            if (!native_zhuyin && cache_live() && h.depth && head.size() + h.depth - 1 < 64) {
                if (auto found = cache->rows.find(h.text); found != cache->rows.end()) {
                    h.parent = std::make_shared<TokenKV>(h.parent, found->second.kv);
                    scores[i] = found->second.scores;
                    cache->order.splice(cache->order.end(), cache->order, found->second.order);
                    {
                        std::lock_guard lock(session->mutex);
                        if (!cancelled()) {
                            ++session->hits;
                        }
                    }
                    continue;
                }
                {
                    std::lock_guard lock(session->mutex);
                    if (!cancelled()) {
                        ++session->misses;
                    }
                }
            }
            batches[h.depth].push_back(static_cast<int>(i));
        }
        const auto slots = static_cast<size_t>(model.batch_slots());
        for (const auto& [depth, batch] : batches) {
            for (size_t offset = 0; offset < batch.size(); offset += slots) {
                if (cancelled()) {
                    return {};
                }
                std::vector<int> indices(
                    batch.begin() + static_cast<ptrdiff_t>(offset),
                    batch.begin() + static_cast<ptrdiff_t>(std::min(batch.size(), offset + slots)));
                if (!depth) {
                    for (int i : indices) {
                        scores[i] = std::make_shared<const std::vector<float>>(root.front());
                    }
                    continue;
                }
                const auto live = indices.size();
                if (fast || native_zhuyin) {
                    indices.resize(native_rows, indices.back());
                }
                const int pos = static_cast<int>(head.size()) + depth - 1;
                std::vector<int32_t> tokens;
                if (pos >= 64) {
                    // Release decoder uses a sliding 63-character history. Absolute
                    // positions restart when it slides, so cached old positions cannot be reused.
                    for (int i : indices) {
                        auto h = head;
                        for (const auto& c : chars(active[i].text)) {
                            h.push_back(vocab.contains(c) ? vocab.at(c) : UNK);
                        }
                        if (h.size() > 64) {
                            h.erase(h.begin() + 1, h.end() - 63);
                        }
                        tokens.insert(tokens.end(), h.begin(), h.end());
                    }
                    std::vector<std::vector<float>> lp;
                    prefix_valid = false;
                    resident_cache.reset();
                    if (!allow_forward()) {
                        return {};
                    }
                    model.forward(tokens, 64, static_cast<int>(indices.size()), 0, lp);
                    for (size_t j = 0; j < live; ++j) {
                        scores[indices[j]] =
                            std::make_shared<const std::vector<float>>(std::move(lp[j]));
                    }
                    continue;
                }
                // Sliding tiles overwrite position zero. Only an incremental
                // tile needs the shared head restored after a slide.
                if (!prefix_valid) {
                    // Prefill writes the shared prefix cells. A failed graph
                    // must not leave another composition's owner marked valid.
                    resident_cache.reset();
                    std::vector<std::vector<float>> prefix;
                    if (!allow_forward()) {
                        return {};
                    }
                    model.forward(head, static_cast<int>(head.size()), 1, 0, prefix);
                    model.filled_prefix_slots = 1;
                    if (cancelled()) {
                        return {};
                    }
                    prefix_valid = true;
                    resident_cache = cache;
                }
                model.fill_prefix_slots(static_cast<int>(indices.size()), static_cast<int>(head.size()));
                for (size_t j = 0; j < indices.size(); ++j) {
                    auto& h = active[indices[j]];
                    auto p = h.parent;
                    for (int k = pos - 1; p; --k, p = p->parent) {
                        copy_slot(model, static_cast<int>(j), k, p->data.get());
                    }
                    tokens.push_back(h.token);
                }
                std::vector<std::vector<float>> lp;
                if (!allow_forward()) {
                    return {};
                }
                model.forward(tokens, 1, static_cast<int>(indices.size()), pos, lp);
                for (size_t j = 0; j < live; ++j) {
                    auto& h = active[indices[j]];
                    auto values = std::make_shared_for_overwrite<float[]>(model.token_values());
                    copy_slot(model, static_cast<int>(j), pos, values.get());
                    h.parent = std::make_shared<TokenKV>(h.parent, std::move(values));
                    scores[indices[j]] = std::make_shared<const std::vector<float>>(std::move(lp[j]));
                    remember_row(h, scores[indices[j]]);
                }
            }
        }
        return cancelled() ? std::vector<Scores>{} : scores;
    }
    double ending(const std::vector<float>& lp) const {
        double sum = 0;
        for (int i : pack->punctuation) {
            sum += std::exp(lp[i]);
        }
        return std::log(std::max(sum, 1e-300));
    }
    Menu decode(MenuRequest request, const std::vector<std::vector<Arc>>& arcs, int n,
                const std::string& context, const std::string& spelling,
                const std::vector<std::string>& sounds) {
        auto previous = chars(context);
        auto keep = ChineseModel::context_limit;
        if (traditional && !sounds.empty()) {
            keep = std::min(keep, 63 - std::min<size_t>(63, sounds.size()));
        }
        std::vector<int> remaining;
        bool dense = false;
        // Preserve the original Simplified search, including sliding context
        // and ambiguous splits, throughout its former 30-key editable window.
        if (fast && sounds.empty() && (traditional || n > 30) &&
            static_cast<size_t>(n) > 63 - std::min(previous.size(), keep)) {
            // Minimum remaining emissions keep at least one complete parse
            // inside the dense budget, even when longer splits rank higher.
            remaining.assign(static_cast<size_t>(n) + 1, n + 1);
            remaining[n] = 0;
            for (int pos = n - 1; pos >= 0; --pos) {
                for (const auto& arc : arcs[pos]) {
                    remaining[pos] =
                        std::min(remaining[pos], remaining[arc.end] + (arc.options.empty() ? 0 : 1));
                }
            }
            const auto retained = std::min(previous.size(), keep);
            dense = static_cast<size_t>(remaining[0]) > 63 - retained;
            if (dense) {
                if (remaining[0] > static_cast<int>(pinyin_dense_syllables)) {
                    throw std::length_error("Pinyin reading exceeds its syllable bound");
                }
                // A fixed reservation keeps the graph head stable as a dense
                // reading grows, rather than rebuilding 64 positions per step.
                keep = std::min(keep, 63 - pinyin_dense_syllables);
            }
        }
        if (previous.size() > keep) {
            previous.erase(previous.begin(), previous.end() - static_cast<ptrdiff_t>(keep));
        }
        std::vector<int32_t> head{BOS};
        for (const auto& c : previous) {
            head.push_back(vocab.contains(c) ? vocab.at(c) : UNK);
        }
        if (cache_live() && cache->head != head) {
            // Context changes arrive on the calculation worker. Dropping an old
            // memo here never frees its buffers from a key or field callback.
            discard_frontier();
            discard_pinyin();
            cache->rows.clear();
            cache->order.clear();
            cache->root.clear();
            cache->head = head;
            cache->bytes = 512 + head.size() * sizeof(int32_t);
            update_cache_stats();
        }
        std::vector<std::vector<float>> root;
        if (cache_live() && !cache->root.empty() && prefix_valid && resident_cache.lock() == cache) {
            root = cache->root;
        } else {
            prefix_valid = false;
            resident_cache.reset();
            if (!allow_forward()) {
                return {};
            }
            model.forward(head, static_cast<int>(head.size()), 1, 0, root);
            model.filled_prefix_slots = 1;
            if (cancelled()) {
                return {};
            }
            prefix_valid = true;
            resident_cache = cache;
            if (cache_live()) {
                if (cache->root.empty()) {
                    cache->bytes += root.front().size() * sizeof(float);
                }
                cache->root = root;
                update_cache_stats();
            }
        }
        Lattice lattice(static_cast<size_t>(n) + 1);
        const auto frontier_context = native_zhuyin ? join(previous, 0, previous.size()) : std::string{};
        int start = 0;
        std::vector<PinyinArc> graph;
        if (fast && cache_live()) {
            for (int pos = 0; pos < n; ++pos) {
                for (const auto& arc : arcs[pos]) {
                    graph.push_back(
                        {pos, arc.end, dense ? remaining[arc.end] : -1, arc.sound, arc.suffix});
                }
            }
            start = resume_pinyin(lattice, graph);
        }
        if (native_zhuyin && cache_live() && !cache->frontier.empty()) {
            if (cache->frontier_context == frontier_context &&
                cache->frontier_sounds.size() <= sounds.size() &&
                std::equal(cache->frontier_sounds.begin(), cache->frontier_sounds.end(),
                           sounds.begin())) {
                start = static_cast<int>(cache->frontier_sounds.size());
                for (const auto& candidate : cache->frontier) {
                    lattice[start].emplace(candidate.text, candidate);
                }
                std::lock_guard lock(session->mutex);
                if (cache_live() && session->cache == cache) {
                    ++session->frontier_hits;
                }
            } else {
                discard_frontier();
            }
        }
        if (!start) {
            lattice[0][""] = Hypothesis{};
        }
        for (int pos = start; pos < n; ++pos) {
            if (cancelled()) {
                return {};
            }
            // Seven letters cover the longest arc. A shorter edit may reuse
            // a checkpoint only after the exact graph comparison above.
            if (!graph.empty() && pos > start && pos == n - max_syllable_letters && cache_live()) {
                remember_pinyin(lattice, graph, pos);
            }
            std::vector<Hypothesis> active;
            for (auto& [text, h] : lattice[pos]) {
                active.push_back(std::move(h));
            }
            lattice[pos].clear();
            if (active.empty()) {
                continue;
            }
            std::sort(active.begin(), active.end(), better);
            if (active.size() > static_cast<size_t>(beam)) {
                active.resize(beam);
            }
            if (native_zhuyin && cache_live() && pos > start) {
                // A newer syllable can cancel a long rebuild before it reaches
                // the final checkpoint. Publish complete prefix states along
                // the way, before cutoff or whole-phrase reranking changes
                // their scores. Single-syllable extensions need no extra save.
                std::vector<std::string> prefix(sounds.begin(), sounds.begin() + pos);
                remember_frontier(active, prefix, frontier_context);
            }
            if (cutoff > 0 && !active.empty()) {
                const double floor = active.front().guided - cutoff;
                std::erase_if(active,
                              [floor](const auto& candidate) { return candidate.guided < floor; });
            }
            // Only a Pinyin separator advances without consuming a model token.
            std::vector<Hypothesis> unadvanced;
            if (std::any_of(arcs[pos].begin(), arcs[pos].end(),
                            [](const Arc& arc) { return arc.options.empty(); })) {
                unadvanced = active;
            }
            auto lp = predict(active, head, root);
            if (lp.size() != active.size()) {
                return {};
            }
            for (const auto& arc : arcs[pos]) {
                if (arc.options.empty()) { // Explicit apostrophe, consumes no model token.
                    for (const auto& h : unadvanced) {
                        auto& target = lattice[arc.end];
                        auto found = target.find(h.text);
                        if (found == target.end() || h.guided > found->second.guided) {
                            target[h.text] = h;
                        }
                    }
                    continue;
                }
                struct Choice {
                    double score, raw;
                    int row, col;
                };
                std::vector<Choice> choices;
                for (size_t i = 0; i < active.size(); ++i) {
                    const auto& h = active[i];
                    if (dense &&
                        h.depth + 1 + remaining[arc.end] > static_cast<int>(pinyin_dense_syllables)) {
                        continue;
                    }
                    for (size_t j = 0; j < arc.options.size(); ++j) {
                        const auto& o = arc.options[j];
                        if (arc.suffix && (!h.depth || h.text.ends_with(o.text))) {
                            continue;
                        }
                        choices.push_back({h.guided + (*lp[i])[o.token] - o.penalty,
                                           h.raw + (*lp[i])[o.token], static_cast<int>(i),
                                           static_cast<int>(j)});
                    }
                }
                auto cmp = [](const Choice& a, const Choice& b) {
                    return a.score != b.score ? a.score > b.score
                                              : std::tie(a.row, a.col) < std::tie(b.row, b.col);
                };
                const auto count = std::min<size_t>(beam, choices.size());
                std::partial_sort(choices.begin(), choices.begin() + static_cast<ptrdiff_t>(count),
                                  choices.end(), cmp);
                const bool infer_reading = traditional && sounds.empty();
                const auto sound = infer_reading && count ? pinyin_sound(arc.sound) : std::string{};
                for (size_t k = 0; k < count; ++k) {
                    const auto& c = choices[k];
                    const auto& h = active[c.row];
                    const auto& o = arc.options[c.col];
                    Hypothesis next{h.text + o.text, c.score, c.raw, o.token, h.depth + 1, h.parent, {}};
                    // Only toneless Traditional Pinyin infers the segmentation
                    // used by its final reading score. Zhuyin supplies it directly.
                    if (infer_reading) {
                        next.sounds = h.sounds;
                        next.sounds.push_back(sound);
                    }
                    auto& target = lattice[arc.end];
                    auto found = target.find(next.text);
                    if (found == target.end() || next.guided > found->second.guided) {
                        target[next.text] = std::move(next);
                    }
                }
            }
        }
        std::vector<Hypothesis> result;
        for (auto& [text, h] : lattice[n]) {
            result.push_back(std::move(h));
        }
        std::sort(result.begin(), result.end(), better);
        if (result.size() > static_cast<size_t>(beam)) {
            result.resize(beam);
        }
        // Save accumulated LM/arc scores and original sound paths before any
        // whole-reading phrase/channel evidence or boundary reranking.
        remember_frontier(result, sounds, frontier_context);
        if (prewarming) {
            return {}; // Speculation cannot publish or learn a completed choice.
        }
        const auto limit = static_cast<std::size_t>(request.size);
        const bool more = result.size() > limit;
        // A previously selected deeper choice can enter the first page without
        // evaluating fifty endings. Only a survivor of this exact search qualifies.
        const bool promote = more && !request.preferred.empty() &&
                             std::any_of(result.begin(), result.end(),
                                         [&](const auto& h) { return h.text == request.preferred; });
        // Punctuation probability is at most one. The score before its
        // nonpositive log probability is an upper bound, so rows already
        // below the requested page need no final transformer evaluation.
        for (auto& h : result) {
            h.guided = h.raw;
            if (traditional) {
                h.guided += !sounds.empty()
                                ? table.evidence(h.text, sounds, pack->reading, pack->channel)
                                : table.evidence(h.text, h.sounds, 0, 0, true);
            } else {
                h.guided -= pack->final_cost(h.text, spelling);
            }
        }
        std::sort(result.begin(), result.end(), better);
        if (pack->boundary > 0) {
            std::vector<Hypothesis> ranked;
            for (size_t offset = 0; offset < result.size(); offset += 8) {
                if (ranked.size() >= limit && ranked[limit - 1].guided > result[offset].guided + 1e-5) {
                    break;
                }
                const auto end = std::min(result.size(), offset + 8);
                std::vector<Hypothesis> batch(result.begin() + static_cast<ptrdiff_t>(offset),
                                              result.begin() + static_cast<ptrdiff_t>(end));
                auto lp = predict(batch, head, root);
                if (lp.size() != batch.size()) {
                    return {};
                }
                for (size_t i = 0; i < batch.size(); ++i) {
                    batch[i].guided += pack->boundary * ending(*lp[i]);
                    ranked.push_back(std::move(batch[i]));
                }
                std::sort(ranked.begin(), ranked.end(), better);
                if (ranked.size() > limit) {
                    ranked.resize(limit);
                }
            }
            result = std::move(ranked);
        }
        std::vector<std::string> out;
        for (size_t i = 0; i < result.size() && i < limit; ++i) {
            out.push_back(result[i].text);
        }
        if (promote && std::find(out.begin(), out.end(), request.preferred) == out.end()) {
            out.back() = request.preferred;
        }
        return {std::move(out), more};
    }
};
ChineseModel::ChineseModel(const std::filesystem::path& directory, bool traditional, Search search) {
    if (!traditional && (search == Search::FastTraditionalPinyin || search == Search::FrontierZhuyin)) {
        throw std::invalid_argument("Traditional search requires the TW model pack");
    }
    state_ = std::make_unique<State>(directory, traditional, search);
}
ChineseModel::~ChineseModel() {
    state_.reset();
#if defined(__GLIBC__)
    // The reading tables and beam caches leave free pages in several malloc
    // arenas. Return them when the last profile using this pack is removed.
    malloc_trim(0);
#endif
}
std::shared_ptr<ChineseModel::Session> ChineseModel::create_session() const {
    if (!state_->cacheable) {
        return {};
    }
    return std::shared_ptr<Session>(new Session(state_->owner));
}
bool ChineseModel::valid_sound(const std::string& sound) const {
    const auto base = base_sound(sound);
    return !base.empty() && state_->table.by_base.contains(base);
}
bool ChineseModel::zhuyin_matches(const std::vector<std::string>& sounds, std::string_view text) const {
    if (!state_->traditional || sounds.empty() || sounds.size() > 30 || text.empty() ||
        text.size() > 4 * sounds.size() ||
        !g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        return false;
    }
    const auto letters = chars(std::string(text));
    if (letters.size() != sounds.size()) {
        return false;
    }
    for (size_t i = 0; i < letters.size(); ++i) {
        const auto entry = state_->table.singles.find(sounds[i]);
        if (!state_->vocab.contains(letters[i]) || entry == state_->table.singles.end() ||
            !entry->second.contains(letters[i])) {
            return false;
        }
    }
    return true;
}
ChineseModel::TonePlan ChineseModel::pinyin_tones(std::string_view spelling,
                                                  const std::vector<std::string>& choices) const {
    if (!state_->traditional || choices.size() < 2) {
        return {};
    }
    // Use the syllable boundaries already displayed for the first choice.
    // A different segmentation is not evidence for correcting a tone.
    const auto ends = pinyin_endpoints(spelling, choices.front());
    if (ends.empty()) {
        return {};
    }
    std::vector<std::string> spellings, sounds;
    size_t begin = 0;
    for (auto end : ends) {
        auto part = spelling.substr(begin, end - begin);
        while (part.ends_with('\'')) {
            part.remove_suffix(1);
        }
        spellings.emplace_back(part);
        sounds.push_back(pinyin_sound(spellings.back()));
        begin = end;
    }
    // A polyphone may support several tones. Only offer a distinction when
    // the two readings cannot be the same, including at the neutral tone.
    auto mask = [&](size_t i, const std::string& glyph) {
        unsigned bits = 0;
        constexpr std::array<const char*, 5> suffix{"", "ˊ", "ˇ", "ˋ", "˙"};
        for (size_t t = 0; t < suffix.size(); ++t) {
            auto it = state_->table.singles.find(sounds[i] + suffix[t]);
            if (it != state_->table.singles.end() && it->second.contains(glyph)) {
                bits |= 1u << (t + 1);
            }
        }
        return bits;
    };
    const auto first = chars(choices.front());
    for (size_t j = 1; j < choices.size(); ++j) {
        const auto other = chars(choices[j]);
        if (other.size() != first.size()) {
            continue;
        }
        const auto mismatch = std::mismatch(first.begin(), first.end(), other.begin());
        if (mismatch.first == first.end() ||
            !std::equal(mismatch.first + 1, first.end(), mismatch.second + 1)) {
            continue;
        }
        const auto i = static_cast<size_t>(mismatch.first - first.begin());
        const auto a = mask(i, first[i]), b = mask(i, other[i]);
        if (!a || !b || (a & b)) {
            continue;
        }
        TonePlan plan;
        plan.tone.syllable = spellings[i];
        plan.tone.index = i;
        for (const auto& choice : choices) {
            const auto units = chars(choice);
            bool fits = units.size() == sounds.size();
            for (size_t n = 0; fits && n < units.size(); ++n) {
                if (units[n] != first[n]) {
                    const auto base = state_->table.by_base.find(sounds[n]);
                    fits = base != state_->table.by_base.end() && base->second.contains(units[n]);
                }
            }
            unsigned options = fits ? mask(i, units[i]) : 0;
            plan.compatible.push_back(options);
            plan.tone.mask |= options;
        }
        return plan;
    }
    return {};
}
std::vector<std::size_t> ChineseModel::pinyin_endpoints(std::string_view spelling,
                                                        std::string_view converted) const {
    if (spelling.size() > pinyin_keys) {
        throw std::length_error("Pinyin reading exceeds its raw-key bound");
    }
    std::map<size_t, std::vector<size_t>> paths{{0, {}}};
    const auto output = chars(std::string(converted));
    for (size_t j = 0; j < output.size(); ++j) {
        std::map<size_t, std::vector<size_t>> next;
        for (const auto& [before, ends] : paths) {
            size_t p = before;
            while (p < spelling.size() && spelling[p] == '\'') {
                ++p;
            }
            for (size_t end = p + 1; end <= std::min(spelling.size(), p + max_syllable_letters); ++end) {
                const auto sound = std::string(spelling.substr(p, end - p));
                const auto entry = state_->syllables.find(sound);
                bool matches =
                    entry != state_->syllables.end() &&
                    std::any_of(entry->second.begin(), entry->second.end(),
                                [&](const Option& option) { return option.text == output[j]; });
                matches |= !state_->traditional && j > 0 && output[j] == "儿" && sound == erhua_suffix;
                if (!matches) {
                    continue;
                }
                size_t consumed = end;
                while (consumed < spelling.size() && spelling[consumed] == '\'') {
                    ++consumed;
                }
                auto endpoints = ends;
                endpoints.push_back(consumed);
                next.try_emplace(consumed, std::move(endpoints));
            }
        }
        paths = std::move(next);
    }
    if (auto found = paths.find(spelling.size()); found != paths.end()) {
        return found->second;
    }
    return {};
}
std::size_t ChineseModel::pinyin_prefix_length(std::string_view spelling) const {
    if (spelling.size() > pinyin_keys) {
        throw std::length_error("Pinyin reading exceeds its raw-key bound");
    }
    std::vector<bool> reachable(spelling.size() + 1);
    reachable[0] = true;
    size_t longest = 0;
    for (size_t p = 0; p < spelling.size(); ++p) {
        if (reachable[p]) {
            if (spelling[p] == '\'' && p > 0) {
                reachable[p + 1] = true;
                longest = std::max(longest, p + 1);
                continue;
            }
            for (size_t end = p + 1; end <= std::min(spelling.size(), p + max_syllable_letters); ++end) {
                const auto s = std::string(spelling.substr(p, end - p));
                if (state_->syllables.contains(s) ||
                    (!state_->traditional && s == erhua_suffix && p > 0)) {
                    reachable[end] = true;
                    longest = std::max(longest, end);
                }
            }
        }
    }
    return longest;
}
ChineseModel::PinyinBounds ChineseModel::pinyin_bounds(std::string_view spelling) const {
    if (spelling.size() > pinyin_keys) {
        throw std::length_error("Pinyin reading exceeds its raw-key bound");
    }
    const auto n = spelling.size();
    const auto unreachable = n + 2;
    std::vector<size_t> minimum(n + 1, unreachable);
    minimum[0] = 0;
    PinyinBounds result;
    for (size_t p = 0; p < n; ++p) {
        if (minimum[p] == unreachable) {
            continue;
        }
        if (spelling[p] == '\'' && p > 0) {
            minimum[p + 1] = std::min(minimum[p + 1], minimum[p]);
            result.prefix_keys = std::max(result.prefix_keys, p + 1);
            continue;
        }
        for (size_t end = p + 1; end <= std::min(n, p + max_syllable_letters); ++end) {
            const auto sound = std::string(spelling.substr(p, end - p));
            if (state_->syllables.contains(sound) ||
                (!state_->traditional && sound == erhua_suffix && p > 0)) {
                minimum[end] = std::min(minimum[end], minimum[p] + 1);
                result.prefix_keys = std::max(result.prefix_keys, end);
            }
        }
    }
    result.minimum_syllables = minimum[result.prefix_keys];
    result.next_minimum_max = result.minimum_syllables;
    if (n + 1 <= pinyin_dense_syllables) {
        // One output character consumes at least one raw key. Ordinary short
        // readings cannot cross the bound, even after the next key completes.
        return result;
    }
    // Appending a key changes only syllables ending at that key. Reuse all
    // existing prefix distances instead of running a full parse 26 times.
    for (char key = 'a'; key <= 'z'; ++key) {
        auto next = unreachable;
        constexpr size_t suffix = max_syllable_letters - 1;
        for (size_t p = n > suffix ? n - suffix : 0; p <= n; ++p) {
            if (minimum[p] == unreachable) {
                continue;
            }
            auto sound = std::string(spelling.substr(p));
            sound += key;
            if (state_->syllables.contains(sound) ||
                (!state_->traditional && sound == erhua_suffix && p > 0)) {
                next = std::min(next, minimum[p] + 1);
            }
        }
        if (next != unreachable) {
            result.next_minimum_max = std::max(result.next_minimum_max, next);
        }
    }
    return result;
}
std::vector<std::string> ChineseModel::pinyin(const std::string& raw_spelling,
                                              const std::string& context, std::stop_token stop,
                                              const std::shared_ptr<Session>& composition) {
    return pinyin_menu(raw_spelling, context, {MenuSize::Initial}, stop, composition).choices;
}
ChineseModel::Menu ChineseModel::pinyin_menu(const std::string& raw_spelling, const std::string& context,
                                             MenuRequest request, std::stop_token stop,
                                             const std::shared_ptr<Session>& composition) {
    if (state_->native_zhuyin) {
        throw std::logic_error("Native Zhuyin search does not serve Pinyin");
    }
    auto spelling = raw_spelling;
    for (const auto* umlaut : {"ü", "Ü"}) {
        for (size_t at = 0; (at = spelling.find(umlaut, at)) != std::string::npos;) {
            spelling.replace(at, 2, "v");
        }
    }
    for (auto& letter : spelling) {
        if (letter >= 'A' && letter <= 'Z') {
            letter = static_cast<char>(letter - 'A' + 'a');
        }
    }
    if (spelling.size() > pinyin_keys) {
        throw std::length_error("Pinyin reading exceeds its raw-key bound");
    }
    std::lock_guard lock(state_->mutex);
    state_->stop = stop;
    State::ScopedSession binding(*state_, composition);
    if (state_->cancelled()) {
        return {};
    }
    if (spelling.empty()) {
        return {};
    }
    const auto n = static_cast<int>(spelling.size());
    std::vector<std::vector<Arc>> arcs(n);
    std::vector<bool> reachable(n + 1);
    reachable[n] = true;
    for (int p = n - 1; p >= 0; --p) {
        if (spelling[p] == '\'' && p > 0 && reachable[p + 1]) {
            arcs[p].push_back({p + 1, "", {}});
        }
        for (int end = p + 1; end <= std::min(n, p + max_syllable_letters); ++end) {
            if (reachable[end]) {
                const auto s = spelling.substr(p, end - p);
                auto it = state_->syllables.find(s);
                if (it != state_->syllables.end()) {
                    arcs[p].push_back({end, s, it->second});
                }
                if (!state_->traditional && s == erhua_suffix && p > 0 && state_->vocab.contains("儿")) {
                    arcs[p].push_back({end, s, {{"儿", state_->vocab.at("儿"), 0}}, true});
                }
            }
        }
        reachable[p] = !arcs[p].empty();
    }
    return reachable[0] ? state_->decode(request, arcs, n, context, spelling, {}) : Menu{};
}
std::vector<std::string> ChineseModel::zhuyin(const std::vector<std::string>& sounds,
                                              const std::string& context, std::stop_token stop,
                                              const std::shared_ptr<Session>& composition) {
    return zhuyin_menu(sounds, context, {MenuSize::Initial}, stop, composition).choices;
}
ChineseModel::Menu ChineseModel::zhuyin_menu(const std::vector<std::string>& sounds,
                                             const std::string& context, MenuRequest request,
                                             std::stop_token stop,
                                             const std::shared_ptr<Session>& composition) {
    return zhuyin_query(request, sounds, context, stop, composition, 0, nullptr);
}
std::size_t ChineseModel::prewarm_zhuyin(const std::vector<std::string>& sounds,
                                         const std::string& context, std::stop_token stop,
                                         const std::shared_ptr<Session>& composition) {
    if (!state_->native_zhuyin) {
        return 0;
    }
    std::size_t used = 0;
    (void)zhuyin_query({MenuSize::Initial}, sounds, context, stop, composition, 24, &used);
    return used;
}
ChineseModel::Menu ChineseModel::zhuyin_query(MenuRequest request,
                                              const std::vector<std::string>& sounds,
                                              const std::string& context, std::stop_token stop,
                                              const std::shared_ptr<Session>& composition,
                                              std::size_t budget, std::size_t* used) {
    if (state_->traditional && state_->fast) {
        throw std::logic_error("Traditional Pinyin fast search does not serve Zhuyin");
    }
    std::lock_guard lock(state_->mutex);
    state_->stop = stop;
    state_->prewarming = budget != 0;
    state_->prewarm_left = budget;
    struct ResetBudget {
        State& state;
        std::size_t budget;
        std::size_t* used;
        ~ResetBudget() {
            if (used) {
                *used = budget - state.prewarm_left;
            }
            state.prewarming = false;
        }
    } reset{*state_, budget, used};
    State::ScopedSession binding(*state_, composition);
    if (budget && !state_->cache_live()) {
        return {};
    }
    if (state_->cancelled()) {
        return {};
    }
    if (sounds.empty() || sounds.size() > 30) {
        return {};
    }
    std::vector<std::vector<Arc>> arcs(sounds.size());
    for (size_t i = 0; i < sounds.size(); ++i) {
        Arc arc{static_cast<int>(i) + 1, sounds[i], {}};
        auto s = state_->table.singles.find(sounds[i]);
        if (s != state_->table.singles.end()) {
            for (const auto& [c, score] : s->second) {
                if (state_->vocab.contains(c)) {
                    arc.options.push_back({c, state_->vocab.at(c), 0});
                }
            }
            if (arc.options.empty() && !s->second.empty()) {
                auto best =
                    std::max_element(s->second.begin(), s->second.end(),
                                     [](const auto& a, const auto& b) { return a.second < b.second; });
                arc.options.push_back({best->first, UNK, 0});
            }
        } else if (auto b = state_->table.by_base.find(base_sound(sounds[i]));
                   b != state_->table.by_base.end()) {
            for (const auto& [c, score] : b->second) {
                if (state_->vocab.contains(c)) {
                    arc.options.push_back({c, state_->vocab.at(c), 5});
                }
            }
        }
        if (arc.options.empty()) {
            arc.options.push_back({sounds[i], UNK, 5});
        }
        if (state_->native_zhuyin &&
            std::any_of(arc.options.begin(), arc.options.end(),
                        [](const Option& option) { return option.token == UNK; })) {
            // Raw fallback text can spell the same bytes as a real token with
            // another depth. It must not share text-keyed rows with that token.
            state_->cache.reset();
        }
        arcs[i].push_back(std::move(arc));
    }
    return state_->decode(request, arcs, static_cast<int>(sounds.size()), context, "", sounds);
}
} // namespace framekeyboard
