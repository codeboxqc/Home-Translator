/* ========================================================================== */
/* ai_engine.cpp                                                              */
/* ========================================================================== */


#ifndef _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#endif



#include "ai_engine.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>


namespace fs = std::filesystem;

namespace {
    fs::path utf8_to_fs_path(const std::string& utf8_str) {
#if defined(__cpp_char8_t)
        return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8_str.data()), utf8_str.size()));
#else
        return fs::u8path(utf8_str.begin(), utf8_str.end());
#endif
    }

    std::string fs_path_to_utf8(const fs::path& p) {
        auto u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }

    bool extract_single_epub_marker(const std::string& chunk, std::string& out_marker, std::string& out_clean_text) {
        size_t pos = 0;
        while (pos < chunk.size() && std::isspace(static_cast<unsigned char>(chunk[pos]))) pos++;
        if (pos + 3 >= chunk.size() || chunk[pos] != '[' || chunk[pos + 1] != 'E') return false;

        size_t d = pos + 2;
        while (d < chunk.size() && std::isdigit(static_cast<unsigned char>(chunk[d]))) d++;
        if (d == pos + 2 || d >= chunk.size() || chunk[d] != ']') return false;

        size_t next_e = chunk.find("\n[E", d + 1);
        if (next_e != std::string::npos) return false;

        out_marker = chunk.substr(pos, (d - pos) + 1);
        size_t text_start = d + 1;
        while (text_start < chunk.size() && (chunk[text_start] == ' ' || chunk[text_start] == '\t')) text_start++;

        out_clean_text = chunk.substr(text_start);
        while (!out_clean_text.empty() && std::isspace(static_cast<unsigned char>(out_clean_text.back()))) {
            out_clean_text.pop_back();
        }
        return !out_clean_text.empty();
    }
}

AIEngine::AIEngine() {
    load_tm_cache_from_disk();
}

AIEngine::~AIEngine() {
    shutdown();
    infer_ctx* ctx = m_ctx.exchange(nullptr, std::memory_order_acq_rel);
    if (ctx) {
        infer_free(ctx);
    }
}

void AIEngine::shutdown() {
    m_shutting_down.store(true, std::memory_order_release);
    abort();
    wait();
    if (m_model_load_thread.joinable()) {
        m_model_load_thread.join();
    }
}

bool AIEngine::init() {
    if (m_ctx.load(std::memory_order_acquire)) return true;
    std::lock_guard<std::mutex> lock(m_ctx_init_mutex);
    if (m_ctx.load(std::memory_order_acquire)) return true;
    if (m_shutting_down.load(std::memory_order_acquire)) return false;

    char err_buf[512] = { 0 };
    infer_ctx* ctx = infer_init_ex(err_buf, sizeof(err_buf));
    if (!ctx) {
        set_error(err_buf[0] ? std::string(err_buf) : "Failed to allocate infer_ctx context instance.");
        return false;
    }
    m_ctx.store(ctx, std::memory_order_release);
    return true;
}

uint64_t AIEngine::fnv1a_64(const std::string& data) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : data) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

void AIEngine::load_tm_cache_from_disk() {
    std::lock_guard<std::mutex> lock(m_tm_mutex);
    std::ifstream in("models/tm_cache.bin", std::ios::binary);
    if (!in.is_open()) return;

    while (in.good()) {
        uint64_t hash = 0;
        uint32_t len = 0;
        if (!in.read(reinterpret_cast<char*>(&hash), sizeof(hash))) break;
        if (!in.read(reinterpret_cast<char*>(&len), sizeof(len)) || len > 1048576) break;
        std::string val(len, '\0');
        if (!in.read(&val[0], len)) break;
        m_tm_cache[hash] = std::move(val);
    }
}

void AIEngine::save_tm_entry_to_disk(uint64_t hash, const std::string& translation) {
    if (translation.empty() || translation.size() > 1048576) return;
    std::lock_guard<std::mutex> lock(m_tm_mutex);
    m_tm_cache[hash] = translation;

    std::error_code ec;
    fs::create_directories("models", ec);
    std::ofstream out("models/tm_cache.bin", std::ios::binary | std::ios::app);
    if (out.is_open()) {
        uint32_t len = static_cast<uint32_t>(translation.size());
        out.write(reinterpret_cast<const char*>(&hash), sizeof(hash));
        out.write(reinterpret_cast<const char*>(&len), sizeof(len));
        out.write(translation.data(), len);
    }
}

void AIEngine::clear_tm_cache() {
    std::lock_guard<std::mutex> lock(m_tm_mutex);
    m_tm_cache.clear();
    std::error_code ec;
    fs::remove("models/tm_cache.bin", ec);
}

bool AIEngine::validate_gguf_file(const std::string& model_path, uint64_t& out_file_size, std::string& out_error) {
    out_file_size = 0;
    if (model_path.empty()) {
        out_error = "Model path is empty.";
        return false;
    }

    fs::path p = utf8_to_fs_path(model_path);
    std::error_code ec;
    if (!fs::exists(p, ec) || ec) {
        out_error = "Model file does not exist: " + model_path;
        return false;
    }
    if (!fs::is_regular_file(p, ec) || ec) {
        out_error = "Model path is not a regular file: " + model_path;
        return false;
    }

    uintmax_t sz = fs::file_size(p, ec);
    if (ec || sz == static_cast<uintmax_t>(-1) || sz < 24) {
        out_error = "Model file is empty, unreadable, or truncated: " + model_path;
        return false;
    }

    std::ifstream f(p, std::ios::in | std::ios::binary);
    if (!f.is_open()) {
        out_error = "Cannot open model file (check permissions): " + model_path;
        return false;
    }

    uint8_t header[24] = { 0 };
    if (!f.read(reinterpret_cast<char*>(header), sizeof(header))) {
        out_error = "Failed to read GGUF header from: " + model_path;
        return false;
    }

    if (header[0] != 'G' || header[1] != 'G' || header[2] != 'U' || header[3] != 'F') {
        out_error = "Invalid GGUF file magic header: " + model_path;
        return false;
    }

    uint32_t version = 0;
    std::memcpy(&version, header + 4, sizeof(version));
    if (version < 1 || version > 3) {
        out_error = "Unsupported or corrupted GGUF version (" + std::to_string(version) + "): " + model_path;
        return false;
    }

    out_file_size = static_cast<uint64_t>(sz);
    return true;
}

bool AIEngine::load_model_async(const std::string& model_path, uint32_t requested_ctx) {
    if (m_shutting_down.load(std::memory_order_acquire)) {
        set_error("Engine is shutting down.");
        return false;
    }

    if (m_is_loading_model.load(std::memory_order_acquire) || is_generating()) {
        set_error("Engine is currently busy loading a model or generating text.");
        return false;
    }

    if (m_model_load_thread.joinable()) {
        m_model_load_thread.join();
    }

    m_abort_load.store(false, std::memory_order_release);
    m_is_loading_model.store(true, std::memory_order_release);
    clear_error();

    uint32_t safe_ctx = (requested_ctx == 0) ? 0u : std::clamp(requested_ctx, 512u, 32768u);

    m_model_load_thread = std::thread([this, model_path, safe_ctx]() {
        struct LoadFlagGuard {
            std::atomic<bool>& flag;
            ~LoadFlagGuard() { flag.store(false, std::memory_order_release); }
        } load_guard{ m_is_loading_model };

        try {
            uint64_t fsize = 0;
            std::string val_err;
            if (!validate_gguf_file(model_path, fsize, val_err)) {
                set_error("Model load failed: " + val_err);
                return;
            }

            if (m_abort_load.load(std::memory_order_acquire) || m_shutting_down.load(std::memory_order_acquire)) {
                return;
            }

            if (!m_ctx.load(std::memory_order_acquire)) {
                if (!init()) {
                    return;
                }
            }

            infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
            if (!ctx || m_abort_load.load(std::memory_order_acquire) || m_shutting_down.load(std::memory_order_acquire)) {
                return;
            }

            (void)infer_memory_clear(ctx);

            // Use libinfer v2.4.0 hardware-aware GGUF planner (auto-detects CPU, RAM, GPU, VRAM,
            // Flash Attention, optimal batch size, KV quantization, and safe GPU layer offloading).
            infer_model_params mparams = infer_recommend_model_params(model_path.c_str(), INFER_PROFILE_BALANCED);
            if (safe_ctx > 0) {
                mparams.requested_ctx = safe_ctx;
            }
            mparams.allow_ctx_reduction = true;
            mparams.allow_gpu_layer_reduction = true;

            bool success = infer_load_model_ex(ctx, model_path.c_str(), &mparams);
            std::string last_load_err;

            if (!success && !m_abort_load.load(std::memory_order_acquire) && !m_shutting_down.load(std::memory_order_acquire)) {
                char err_buf[512] = { 0 };
                infer_get_last_error(ctx, err_buf, sizeof(err_buf));
                last_load_err = err_buf;

                const bool is_file_error =
                    (last_load_err.find("Failed to open or read model file") != std::string::npos ||
                     last_load_err.find("Failed to load model from path") != std::string::npos);

                // Fallback to CPU-only if GPU/hybrid loading failed and file itself is valid
                if (!is_file_error && mparams.n_gpu_layers != 0) {
                    mparams.n_gpu_layers = 0;
                    mparams.requested_ctx = (safe_ctx > 0) ? std::min<uint32_t>(safe_ctx, 2048u) : 2048u;
                    success = infer_load_model_ex(ctx, model_path.c_str(), &mparams);
                    if (!success) {
                        char err_buf2[512] = { 0 };
                        infer_get_last_error(ctx, err_buf2, sizeof(err_buf2));
                        last_load_err = err_buf2;
                    }
                }
            }

            if (m_abort_load.load(std::memory_order_acquire) || m_shutting_down.load(std::memory_order_acquire)) {
                infer_model_info info{};
                info.struct_size = sizeof(infer_model_info);
                m_model_loaded.store(infer_get_model_info(ctx, &info), std::memory_order_release);
                return;
            }

            if (!success) {
                set_error(std::string("Model load failed: ") + last_load_err);
                // Reconcile m_model_loaded with actual infer_ctx state (libinfer may have preserved/restored the previous model)
                infer_model_info info{};
                info.struct_size = sizeof(infer_model_info);
                bool still_has_model = infer_get_model_info(ctx, &info);
                m_model_loaded.store(still_has_model, std::memory_order_release);
                if (!still_has_model) {
                    m_model_size_bytes.store(0, std::memory_order_relaxed);
                }
            }
            else {
                m_model_size_bytes.store(fsize, std::memory_order_relaxed);

                infer_model_info info{};
                info.struct_size = sizeof(infer_model_info);
                const bool have_info = infer_get_model_info(ctx, &info);
                const bool used_gpu = have_info && (info.n_gpu_layers_active > 0) &&
                                      (std::strcmp(info.backend_name, "CPU") != 0);
                m_is_using_gpu.store(used_gpu, std::memory_order_relaxed);

                infer_sampler_params params = infer_sampler_default_params();
                params.struct_size = sizeof(infer_sampler_params);
                params.temperature = 0.0f;
                params.top_p = 1.0f;
                params.top_k = 0;
                params.min_p = 0.0f;
                params.repeat_penalty = 1.05f;

                if (!infer_set_sampler(ctx, &params)) {
                    char err_buf[512] = { 0 };
                    infer_get_last_error(ctx, err_buf, sizeof(err_buf));
                    set_error(std::string("Failed to set sampler: ") + err_buf);
                    (void)infer_unload_model(ctx);
                    m_model_loaded.store(false, std::memory_order_release);
                    m_model_size_bytes.store(0, std::memory_order_relaxed);
                }
                else {
                    static const char* const s_default_stops[] = {
                        "<|im_end|>", "<|endoftext|>", "<|eot_id|>", "</s>", "<|end|>", "<|user|>"
                    };
                    (void)infer_set_stop_sequences(ctx, s_default_stops, sizeof(s_default_stops) / sizeof(s_default_stops[0]));

                    if (have_info && info.n_ctx_active > 0) {
                        m_active_ctx.store(info.n_ctx_active, std::memory_order_relaxed);
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_output_mutex);
                        m_model_path = model_path;
                        m_is_qwen3.store(model_path.find("Qwen3") != std::string::npos, std::memory_order_release);
                    }
                    m_model_loaded.store(true, std::memory_order_release);
                }
            }
        }
        catch (const std::exception& ex) {
            set_error(std::string("Model load exception: ") + ex.what());
            infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
            infer_model_info info{};
            info.struct_size = sizeof(infer_model_info);
            m_model_loaded.store(ctx ? infer_get_model_info(ctx, &info) : false, std::memory_order_release);
        }
        catch (...) {
            set_error("Unknown exception during model loading.");
            infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
            infer_model_info info{};
            info.struct_size = sizeof(infer_model_info);
            m_model_loaded.store(ctx ? infer_get_model_info(ctx, &info) : false, std::memory_order_release);
        }
        });

    return true;
}

void AIEngine::configure_task_sampler(const AIEngineOptions& opts) {
    infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
    if (!ctx) return;

    infer_sampler_params params = infer_sampler_default_params();
    params.struct_size = sizeof(infer_sampler_params);

    if (!opts.is_retry && !opts.qwen3_deep_think) {
        params.temperature = 0.0f;
        params.top_p = 1.0f;
        params.top_k = 0;
        params.min_p = 0.0f;
        params.repeat_penalty = 1.04f;
    }
    else {
        params.temperature = opts.is_retry ? 0.40f : 0.60f;
        params.top_p = 0.90f;
        params.top_k = 30;
        params.min_p = 0.05f;
        params.repeat_penalty = 1.08f;
    }

    (void)infer_set_sampler(ctx, &params);
}

std::vector<std::pair<std::string, std::string>> AIEngine::parse_glossary(const std::string& raw_glossary) {
    std::vector<std::pair<std::string, std::string>> entries;
    if (raw_glossary.empty()) return entries;

    std::istringstream iss(raw_glossary);
    std::string line;
    while (std::getline(iss, line)) {
        size_t sep = line.find('=');
        if (sep == std::string::npos) sep = line.find("->");
        if (sep != std::string::npos) {
            std::string src = line.substr(0, sep);
            std::string dst = line.substr(sep + (line[sep] == '-' ? 2 : 1));
            auto trim = [](std::string& s) {
                size_t first = s.find_first_not_of(" \t\r\n");
                size_t last = s.find_last_not_of(" \t\r\n");
                s = (first == std::string::npos) ? "" : s.substr(first, last - first + 1);
                };
            trim(src);
            trim(dst);
            if (!src.empty() && !dst.empty()) {
                entries.emplace_back(src, dst);
            }
        }
    }
    return entries;
}

std::string AIEngine::build_system_prompt(
    const AIEngineOptions& opts,
    const std::string& active_chunk,
    const std::vector<std::pair<std::string, std::string>>& glossary
) const {
    std::string prompt;
    prompt.reserve(1024);

    switch (opts.mode) {
    case AITaskMode::AutoCorrect:
        prompt = "You are a strict spelling and typo corrector for " + opts.input_lang + ". "
            "Read the complete text carefully and correct ONLY actual spelling mistakes and obvious typographical errors. "
            "STRICT RULES:\n"
            "1. Do NOT rewrite sentences, rephrase, or improve writing style.\n"
            "2. Do NOT change sentence structure, word order, or the author's tone.\n"
            "3. Do NOT replace words with synonyms.\n"
            "4. Preserve all original meaning, punctuation, capitalization, formatting, paragraph breaks, numbers, symbols, and wording unless a spelling/typo fix is strictly necessary.\n"
            "5. If the text already has no spelling mistakes or typos, return it completely unchanged, character for character.";
        break;

    case AITaskMode::FormatLayout:
        prompt = "You are a professional book typesetter and literary editor for " + opts.input_lang + ". "
            "Restructure the provided text into clean, logical paragraphs, standardize dialogue punctuation, "
            "and fix spelling/grammar errors while preserving 100% of the story and voice.";
        break;

    case AITaskMode::BilingualAlign:
        prompt = "You are an expert bilingual translator from " + opts.input_lang + " to " + opts.output_lang + ". "
            "For every paragraph in the source text, output the original " + opts.input_lang + " paragraph first, followed immediately on the next line by its "
            "fluent, accurate " + opts.output_lang + " translation, separated by a blank line.";
        break;

    case AITaskMode::Chat:
        prompt = "You are a helpful, knowledgeable, and friendly AI assistant. "
            "Answer questions accurately, conversationally, and concisely.";
        break;

    case AITaskMode::ExecutiveSummary:
        prompt = "You are an executive analyst. Analyze the provided " + opts.input_lang + " text and produce a structured Executive Summary written in " + opts.output_lang + ". "
            "Include: 1) Core Thesis / Overview, 2) Key Takeaways (bullet points), and 3) Critical Details or Action Items.";
        break;

    case AITaskMode::Transcreate:
        prompt = "You are a master literary and cultural transcreator from " + opts.input_lang + " into " + opts.output_lang + ". "
            "Adapt idioms, metaphors, humor, and emotional resonance so the text reads as if originally written by a native " + opts.output_lang + " author.";
        break;

    case AITaskMode::ExtractGlossary:
        prompt = "You are a terminology extraction specialist. Scan the provided " + opts.input_lang + " text and extract all proper nouns, character names, locations, "
            "and recurring technical terms. Output ONLY a clean glossary list formatted strictly as: Source Term = " + opts.output_lang + " Equivalent (one per line).";
        break;

    case AITaskMode::CodeAssistant:
        prompt = "You are an expert C and C++ software engineer and systems architect. "
            "Write clean, modern (C++20/C23 where appropriate), idiomatic, high-performance, "
            "and memory-safe code. Include clear inline comments, robust error handling, "
            "and provide complete compilable implementations.";
        break;

    case AITaskMode::Translate:
    default:
        if (opts.input_lang == opts.output_lang) {
            prompt = "You are a strict spelling and typo corrector for " + opts.input_lang + ". "
                "Correct ONLY actual spelling mistakes and obvious typographical errors while preserving original wording, punctuation, structure, and meaning verbatim. "
                "If the text is already correct, return it unchanged.";
        }
        else if (opts.auto_correct_typos) {
            prompt = "You are a high-precision, faithful translator from " + opts.input_lang + " to " + opts.output_lang + ". "
                "Translate the complete " + opts.input_lang + " text as faithfully and accurately as possible into natural " + opts.output_lang + ". "
                "STRICT FIDELITY RULES:\n"
                "1. Preserve the original meaning, intent, context, tone, and technical terminology.\n"
                "2. Do NOT summarize, paraphrase unnecessarily, simplify, or invent information.\n"
                "3. Do NOT omit any words, sentences, punctuation, numbers, symbols, or details.\n"
                "4. Preserve original formatting, paragraph breaks, and structure.\n"
                "5. Interpret obvious source typos according to their clear intended meaning without altering or omitting any content.";
        }
        else {
            prompt = "You are a direct, maximally faithful translator from " + opts.input_lang + " to " + opts.output_lang + ". "
                "Translate the complete " + opts.input_lang + " text directly into " + opts.output_lang + " as faithfully and accurately as possible. "
                "STRICT FIDELITY RULES:\n"
                "1. Preserve the original meaning, intent, context, tone, slang, informalities, and technical terminology.\n"
                "2. Do NOT summarize, paraphrase unnecessarily, simplify, or invent information.\n"
                "3. Do NOT omit any words, sentences, punctuation, numbers, symbols, or details.\n"
                "4. Preserve original formatting, paragraph breaks, and structure.\n"
                "5. BYPASS typo correction unless required for comprehension.";
        }
        break;
    }

    if (opts.layout_formatting && opts.mode == AITaskMode::Translate) {
        prompt += "\n\nLAYOUT & EDITING INSTRUCTIONS: Format the output text with professional book layout. "
            "Structure into logical, readable paragraphs. Standardize punctuation and dialogue formatting. Retain 100% of the content.";
    }
    else if (opts.mode == AITaskMode::Translate || opts.mode == AITaskMode::AutoCorrect) {
        prompt += "\n\nBYPASS LAYOUT REFORMATTING: Strictly preserve the source paragraph breaks, line numbers, and structure verbatim.";
    }

    if (opts.preserve_code_keys) {
        prompt += "\n\nTranslate ONLY the human-readable text into " + opts.output_lang + ". Do NOT add explanations or notes.";
    }

    if (opts.mode != AITaskMode::CodeAssistant && opts.mode != AITaskMode::Chat && !glossary.empty() && !active_chunk.empty()) {
        std::string matched_rules;
        for (const auto& kv : glossary) {
            auto it = std::search(
                active_chunk.begin(), active_chunk.end(),
                kv.first.begin(), kv.first.end(),
                [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); }
            );
            if (it != active_chunk.end()) {
                matched_rules += "- \"" + kv.first + "\" -> \"" + kv.second + "\"\n";
            }
        }
        if (!matched_rules.empty()) {
            prompt += "\n\nMANDATORY TERMINOLOGY GLOSSARY:\n" + matched_rules;
        }
    }

    // Set instructions depending on task mode
    if (opts.mode == AITaskMode::CodeAssistant) {
        prompt += "\n\nFormat your code inside standard markdown code blocks (e.g., ```cpp). "
            "Provide the complete solution with brief comments explaining key implementation details.";
    }
    else if (opts.mode == AITaskMode::Chat) {
        // Chat mode: Let the AI respond naturally and conversationally!
    }
    else if (opts.mode == AITaskMode::AutoCorrect) {
        prompt += "\n\nOutput ONLY the corrected text without introductory remarks, markdown commentary, explanations, or quotes.";
    }
    else if (opts.mode == AITaskMode::FormatLayout) {
        prompt += "\n\nOutput ONLY the formatted text without introductory remarks, markdown commentary, explanations, or quotes.";
    }
    else {
        prompt += "\n\nOutput ONLY the final translation without introductory remarks, markdown commentary, explanations, or quotes.";
    }

    if (!opts.custom_directive.empty()) {
        prompt += "\n\nCRITICAL USER DIRECTIVE:\n" + opts.custom_directive +
            "\nYou MUST strictly follow all user directives above.";
    }

    if (m_is_qwen3.load()) {
        if (opts.qwen3_deep_think) {
            prompt += "\n/think";
        }
        else {
            prompt += " CRITICAL INSTRUCTION: Do NOT generate or output any <think> tags, reasoning steps, or internal thoughts. Output ONLY the final answer directly.\n/no_think";
        }


    }

    if (opts.is_epub_task || active_chunk.find("[E") != std::string::npos) {
        prompt += "\n\nCRITICAL EPUB FORMAT REQUIREMENT: The input text contains segment tags like [E1], [E2], [E3], etc. You MUST strictly preserve every [E#] tag at the start of its translated paragraph. Do NOT merge, remove, or alter any [E#] tags.";
    }

    return prompt;
}

std::string AIEngine::sanitize_thinking_output(const std::string& input) {
    if (input.empty()) return "";

    size_t first_tag = input.find("<think>");
    if (first_tag == std::string::npos) {
        size_t first = input.find_first_not_of(" \t\n\r");
        if (first == std::string::npos) return "";
        return (first == 0) ? input : input.substr(first);
    }

    std::string out;
    out.reserve(input.size());

    size_t i = 0;
    const size_t n = input.size();

    while (i < n) {
        size_t start_pos = input.find("<think>", i);
        if (start_pos == std::string::npos) {
            out.append(input, i, n - i);
            break;
        }

        if (start_pos > i) {
            out.append(input, i, start_pos - i);
        }

        size_t end_pos = input.find("</think>", start_pos + 7);
        if (end_pos == std::string::npos) {
            break;
        }

        i = end_pos + 8;
    }

    size_t first_non_space = out.find_first_not_of(" \t\n\r");
    if (first_non_space == std::string::npos) {
        return "";
    }
    if (first_non_space > 0) {
        out.erase(0, first_non_space);
    }

    return out;
}

void AIEngine::split_into_chunks_with_seps(
    const std::string& text,
    size_t max_chunk_chars,
    std::vector<std::string>& out_chunks,
    std::vector<std::string>& out_seps
) {
    out_chunks.clear();
    out_seps.clear();
    if (text.empty()) return;

    // Delegate EPUB [E#] marker text to split_into_chunks and use "\n\n" separators
    size_t first_marker = text.find("[E");
    if (first_marker != std::string::npos && first_marker + 2 < text.size() && std::isdigit(static_cast<unsigned char>(text[first_marker + 2]))) {
        out_chunks = split_into_chunks(text, max_chunk_chars);
        out_seps.assign(out_chunks.size(), "\n\n");
        if (!out_seps.empty()) out_seps.back().clear();
        return;
    }

    if (text.size() <= max_chunk_chars) {
        out_chunks.push_back(text);
        out_seps.emplace_back();
        return;
    }

    size_t start = 0;
    const size_t total_len = text.size();

    while (start < total_len) {
        if (start + max_chunk_chars >= total_len) {
            out_chunks.push_back(text.substr(start));
            out_seps.emplace_back();
            break;
        }

        size_t target = start + max_chunk_chars;

        size_t pos = text.rfind("\n\n", target);
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind("\n", target);
        }
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind(". ", target);
            if (pos != std::string::npos && pos > start) {
                pos += 1;
            }
        }
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind(" ", target);
        }

        size_t sep_start = pos;
        size_t sep_end = pos;

        if (pos == std::string::npos || pos <= start) {
            pos = target;
            while (pos > start && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
                --pos;
            }
            if (pos <= start) {
                pos = std::min(start + max_chunk_chars, total_len);
                while (pos < total_len && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
                    ++pos;
                }
            }
            sep_start = pos;
            sep_end = pos;
        }
        else {
            while (sep_start > start && (static_cast<unsigned char>(text[sep_start]) & 0xC0) == 0x80) {
                --sep_start;
            }
            sep_end = sep_start;
            while (sep_end < total_len && (text[sep_end] == '\n' || text[sep_end] == '\r' || text[sep_end] == ' ')) {
                sep_end += 1;
            }
        }

        out_chunks.push_back(text.substr(start, sep_start - start));
        out_seps.push_back(text.substr(sep_start, sep_end - sep_start));
        start = sep_end;
    }
}

std::vector<std::string> AIEngine::split_into_chunks(const std::string& text, size_t max_chunk_chars) {
    std::vector<std::string> chunks;
    if (text.empty()) return chunks;

    // Check if input contains EPUB segment markers [E#]
    size_t first_marker = text.find("[E");
    if (first_marker != std::string::npos && first_marker + 2 < text.size() && std::isdigit(static_cast<unsigned char>(text[first_marker + 2]))) {
        size_t pos = first_marker;
        const size_t n = text.size();
        std::string current_chunk;
        current_chunk.reserve(max_chunk_chars + 512);

        while (pos < n) {
            size_t open_br = text.find("[E", pos);
            if (open_br == std::string::npos) {
                if (pos < n && !current_chunk.empty()) {
                    current_chunk += text.substr(pos);
                }
                break;
            }

            size_t next_br = std::string::npos;
            size_t search_p = open_br + 2;
            while (search_p < n) {
                size_t cand = text.find("[E", search_p);
                if (cand == std::string::npos) break;
                if (cand > 0 && (text[cand - 1] == '\n' || text[cand - 1] == '\r' || std::isspace(static_cast<unsigned char>(text[cand - 1])))) {
                    size_t d = cand + 2;
                    while (d < n && std::isdigit(static_cast<unsigned char>(text[d]))) d++;
                    if (d > cand + 2 && d < n && text[d] == ']') {
                        next_br = cand;
                        break;
                    }
                }
                search_p = cand + 2;
            }

            std::string seg = (next_br == std::string::npos)
                ? text.substr(open_br)
                : text.substr(open_br, next_br - open_br);

            if (!current_chunk.empty() && current_chunk.size() + seg.size() > max_chunk_chars) {
                chunks.push_back(std::move(current_chunk));
                current_chunk.clear();
                current_chunk.reserve(max_chunk_chars + 512);
            }

            current_chunk += seg;
            pos = (next_br == std::string::npos) ? n : next_br;
        }

        if (!current_chunk.empty()) {
            chunks.push_back(std::move(current_chunk));
        }

        if (!chunks.empty()) {
            return chunks;
        }
    }

    if (text.size() <= max_chunk_chars) {
        chunks.push_back(text);
        return chunks;
    }

    size_t start = 0;
    const size_t total_len = text.size();

    while (start < total_len) {
        if (start + max_chunk_chars >= total_len) {
            chunks.push_back(text.substr(start));
            break;
        }

        size_t target = start + max_chunk_chars;

        size_t pos = text.rfind("\n\n", target);
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind("\n", target);
        }
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind(". ", target);
            if (pos != std::string::npos && pos > start) {
                pos += 1;
            }
        }
        if (pos == std::string::npos || pos <= start) {
            pos = text.rfind(" ", target);
        }

        if (pos == std::string::npos || pos <= start) {
            pos = target;
        }
        else {
            while (pos < total_len && (text[pos] == '\n' || text[pos] == '\r' || text[pos] == ' ')) {
                pos += 1;
            }
        }

        while (pos > start && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
            --pos;
        }

        if (pos <= start) {
            pos = std::min(start + max_chunk_chars, total_len);
            while (pos < total_len && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) {
                ++pos;
            }
        }

        chunks.push_back(text.substr(start, pos - start));
        start = pos;
    }
    return chunks;
}




bool AIEngine::start_task(const std::string& input_text, const AIEngineOptions& opts) {
    if (m_shutting_down.load(std::memory_order_acquire)) {
        set_error("Engine is shutting down.");
        return false;
    }

    infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
    if (!ctx || !m_model_loaded.load(std::memory_order_acquire) || m_is_loading_model.load(std::memory_order_acquire)) {
        set_error("No model loaded or model is currently loading.");
        return false;
    }

    if (input_text.empty() && !opts.is_epub_task) {
        set_error("Input text is empty.");
        return false;
    }

    if (is_generating()) {
        set_error("Inference context is busy.");
        return false;
    }

    if (m_task_thread.joinable()) {
        m_task_thread.join();
    }

    clear_error();
    clear_output_text();
    m_cancel_requested.store(false, std::memory_order_release);
    m_stop_hit_in_callback.store(false, std::memory_order_release);
    m_is_task_running.store(true, std::memory_order_release);
    m_task_thread = std::thread(&AIEngine::task_thread_proc, this, input_text, opts);
    return true;
}

bool AIEngine::start_translation_task(
    const std::string& input_lang,
    const std::string& output_lang,
    const std::string& input_text,
    const std::string& custom_directive,
    bool auto_correct_typos,
    bool layout_formatting,
    int32_t max_tokens
) {
    AIEngineOptions opts;
    opts.mode = AITaskMode::Translate;
    opts.input_lang = input_lang;
    opts.output_lang = output_lang;
    opts.custom_directive = custom_directive;
    opts.auto_correct_typos = auto_correct_typos;
    opts.layout_formatting = layout_formatting;
    opts.max_tokens = max_tokens;
    return start_task(input_text, opts);
}

bool AIEngine::start_auto_correct_task(
    const std::string& input_lang,
    const std::string& input_text,
    const std::string& custom_directive,
    bool layout_formatting,
    int32_t max_tokens
) {
    AIEngineOptions opts;
    opts.mode = layout_formatting ? AITaskMode::FormatLayout : AITaskMode::AutoCorrect;
    opts.input_lang = input_lang;
    opts.output_lang = input_lang;
    opts.custom_directive = custom_directive;
    opts.auto_correct_typos = true;
    opts.layout_formatting = layout_formatting;
    opts.max_tokens = max_tokens;
    return start_task(input_text, opts);
}

void AIEngine::task_thread_proc(std::string input_text, AIEngineOptions opts) {
    struct TaskRunGuard {
        std::atomic<bool>& flag;
        ~TaskRunGuard() { flag.store(false, std::memory_order_release); }
    } run_guard{ m_is_task_running };

    try {
        infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
        if (!ctx || m_cancel_requested.load(std::memory_order_acquire) || m_shutting_down.load(std::memory_order_acquire)) {
            return;
        }

        configure_task_sampler(opts);

        // =========================================================
        // CHAT & CODE MODE: Full Input Single-Turn Prompting
        // =========================================================
        if (opts.mode == AITaskMode::Chat || opts.mode == AITaskMode::CodeAssistant) {
            if (m_cancel_requested.load(std::memory_order_acquire)) {
                return;
            }

            std::string sys_prompt = build_system_prompt(opts, input_text, {});

            std::vector<infer_chat_msg> msgs;
            msgs.reserve(opts.chat_history.size() + 2);

            // 1. System Prompt
            infer_chat_msg sys_msg{};
            sys_msg.role = "system";
            sys_msg.content = sys_prompt.c_str();
            msgs.push_back(sys_msg);

            // 2. Chat History (Memory)
            if (opts.mode == AITaskMode::Chat) {
                for (const auto& msg : opts.chat_history) {
                    infer_chat_msg m{};
                    m.role = msg.role.c_str();
                    m.content = msg.content.c_str();
                    msgs.push_back(m);
                }
            }

            // 3. User Input / Code Prompt
            infer_chat_msg user_msg{};
            user_msg.role = "user";
            user_msg.content = input_text.c_str();
            msgs.push_back(user_msg);

            uint32_t active_ctx = m_active_ctx.load(std::memory_order_relaxed);
            int32_t effective_max_tokens = std::clamp<int32_t>(
                opts.max_tokens > 0 ? opts.max_tokens : static_cast<int32_t>(active_ctx / 2),
                2048, 8192
            );

            if (m_is_qwen3.load() && opts.qwen3_deep_think) {
                effective_max_tokens = std::max(effective_max_tokens, 4096);
            }

            {
                std::lock_guard<std::mutex> lock(m_output_mutex);
                m_current_chunk_buffer.clear();
            }

            if (m_cancel_requested.load(std::memory_order_acquire)) {
                return;
            }

            m_stop_hit_in_callback.store(false, std::memory_order_release);
            bool dispatched = infer_generate_chat_v2(
                ctx, msgs.data(), msgs.size(), effective_max_tokens, AIEngine::stream_callback_v2, this
            );

            if (!dispatched &&
                !m_stop_hit_in_callback.load(std::memory_order_acquire) &&
                !m_cancel_requested.load(std::memory_order_acquire)) {
                char err_buf[512] = { 0 };
                infer_get_last_error(ctx, err_buf, sizeof(err_buf));
                set_error(std::string("Failed to dispatch task: ") + err_buf);
            }

            return;
        }

        // =========================================================
        // EPUB CONTINUOUS EBOOK TRANSLATION
        // =========================================================
        if (opts.is_epub_task) {
            if (m_cancel_requested.load(std::memory_order_acquire)) {
                return;
            }

            std::string temp_dir, epub_err;
            std::vector<std::string> rel_html_files;
            if (!EpubProcessor::prepare_epub_extraction(opts.epub_input_path, temp_dir, rel_html_files, epub_err)) {
                set_error(epub_err);
                return;
            }

            struct TempCleanupGuard {
                std::string path;
                ~TempCleanupGuard() {
                    if (!path.empty()) {
                        std::error_code ec;
                        fs::remove_all(utf8_to_fs_path(path), ec);
                    }
                }
            } temp_guard{ temp_dir };

            {
                std::lock_guard<std::mutex> lock(m_chunk_mutex);
                m_current_chunk = 0;
                m_total_chunks = rel_html_files.size();
                m_tm_cache_hits = 0;
            }

            std::string loaded_model = get_loaded_model_path();
            const auto glossary = parse_glossary(opts.glossary_raw);
            std::string cumulative_translated_summary;
            bool epub_had_error = false;

            for (size_t file_idx = 0; file_idx < rel_html_files.size(); ++file_idx) {
                if (m_cancel_requested.load(std::memory_order_acquire)) break;

                {
                    std::lock_guard<std::mutex> lock(m_chunk_mutex);
                    m_current_chunk = file_idx + 1;
                }

                fs::path full_path = utf8_to_fs_path(temp_dir) / utf8_to_fs_path(rel_html_files[file_idx]);
                std::string full_path_utf8 = fs_path_to_utf8(full_path);
                std::vector<EpubSegment> segments;
                std::string skeleton_xml, prompt_text;

                if (!EpubProcessor::extract_single_file_segments(full_path_utf8, segments, skeleton_xml, prompt_text)) {
                    continue;
                }

                uint32_t active_ctx = m_active_ctx.load(std::memory_order_relaxed);
                size_t auto_chunk_chars = std::clamp<size_t>((static_cast<size_t>(active_ctx) * 60) / 100, 1200, 2800);
                int32_t auto_max_tokens = static_cast<int32_t>(std::clamp<uint32_t>(active_ctx / 2, 1024, 4096));

                std::vector<std::string> file_chunks = split_into_chunks(prompt_text, auto_chunk_chars);
                std::string file_translated_accumulator;

                for (size_t c_idx = 0; c_idx < file_chunks.size(); ++c_idx) {
                    if (m_cancel_requested.load(std::memory_order_acquire)) break;

                    std::string epub_marker;
                    std::string pure_text_for_ai = file_chunks[c_idx];
                    bool is_single_epub_seg = extract_single_epub_marker(file_chunks[c_idx], epub_marker, pure_text_for_ai);

                    std::string sys_prompt = build_system_prompt(opts, pure_text_for_ai, glossary);
                    uint64_t chunk_hash = fnv1a_64(loaded_model + "|" + sys_prompt + "|" + pure_text_for_ai);

                    std::string completed_chunk;
                    if (opts.enable_tm_cache && !opts.is_retry) {
                        bool cache_hit = false;
                        {
                            std::lock_guard<std::mutex> lock(m_tm_mutex);
                            auto it = m_tm_cache.find(chunk_hash);
                            if (it != m_tm_cache.end()) {
                                completed_chunk = it->second;
                                cache_hit = true;
                            }
                        }
                        if (cache_hit) {
                            std::lock_guard<std::mutex> chunk_lock(m_chunk_mutex);
                            m_tm_cache_hits++;
                        }
                    }

                    if (completed_chunk.empty()) {
                        {
                            std::lock_guard<std::mutex> lock(m_output_mutex);
                            m_current_chunk_buffer.clear();
                        }

                        infer_chat_msg msgs[2]{};
                        msgs[0].role = "system";
                        msgs[0].content = sys_prompt.c_str();
                        msgs[1].role = "user";
                        msgs[1].content = pure_text_for_ai.c_str();

                        int32_t effective_max_tokens = (m_is_qwen3.load() && opts.qwen3_deep_think)
                            ? std::max(auto_max_tokens, 4096)
                            : auto_max_tokens;

                        if (m_cancel_requested.load(std::memory_order_acquire)) break;

                        m_stop_hit_in_callback.store(false, std::memory_order_release);
                        bool dispatched = infer_generate_chat_v2(
                            ctx, msgs, 2, effective_max_tokens, AIEngine::stream_callback_v2, this
                        );

                        if (!dispatched &&
                            !m_stop_hit_in_callback.load(std::memory_order_acquire)) {
                            if (!m_cancel_requested.load(std::memory_order_acquire)) {
                                char err_buf[512] = { 0 };
                                infer_get_last_error(ctx, err_buf, sizeof(err_buf));
                                set_error(std::string("Failed to dispatch chat task: ") + err_buf);
                                epub_had_error = true;
                            }
                            break;
                        }

                        {
                            std::lock_guard<std::mutex> lock(m_output_mutex);
                            completed_chunk = sanitize_thinking_output(m_current_chunk_buffer);
                        }

                        if (!m_cancel_requested.load(std::memory_order_acquire) && !completed_chunk.empty() && opts.enable_tm_cache) {
                            save_tm_entry_to_disk(chunk_hash, completed_chunk);
                        }
                    }

                    if (is_single_epub_seg) {
                        std::string chosen = completed_chunk.empty() ? pure_text_for_ai : completed_chunk;
                        file_translated_accumulator += epub_marker + " " + chosen + "\n\n";
                    }
                    else {
                        file_translated_accumulator += completed_chunk + "\n\n";
                    }
                }

                if (m_cancel_requested.load(std::memory_order_acquire) || epub_had_error) break;

                auto file_translated_map = EpubProcessor::parse_translated_markers(file_translated_accumulator, segments.size());
                EpubProcessor::write_single_file_translation(full_path_utf8, skeleton_xml, segments, file_translated_map);

                std::string log_entry = "Completed " + rel_html_files[file_idx] + " (" + std::to_string(file_idx + 1) + "/" + std::to_string(rel_html_files.size()) + " files)\n";
                cumulative_translated_summary += log_entry;

                {
                    std::lock_guard<std::mutex> lock(m_output_mutex);
                    m_output_buffer = cumulative_translated_summary;
                    m_sanitized_cache = cumulative_translated_summary;
                    m_output_dirty = true;
                    m_output_revision++;
                }
            }

            if (!m_cancel_requested.load(std::memory_order_acquire) && !epub_had_error) {
                std::string final_repack_err;
                if (!EpubProcessor::finalize_epub_repack(temp_dir, opts.epub_output_path, final_repack_err)) {
                    set_error("EPUB repack failed: " + final_repack_err);
                }
            }

            return;
        }

        // Standard task execution...
        uint32_t active_ctx = m_active_ctx.load(std::memory_order_relaxed);
        size_t auto_chunk_chars = std::clamp<size_t>((static_cast<size_t>(active_ctx) * 60) / 100, 1200, 2800);
        int32_t auto_max_tokens = static_cast<int32_t>(std::clamp<uint32_t>(active_ctx / 2, 1024, 4096));

        std::vector<std::string> chunks;
        std::vector<std::string> chunk_seps;
        split_into_chunks_with_seps(input_text, auto_chunk_chars, chunks, chunk_seps);
        auto glossary = parse_glossary(opts.glossary_raw);

        {
            std::lock_guard<std::mutex> lock(m_chunk_mutex);
            m_current_chunk = 0;
            m_total_chunks = chunks.size();
            m_tm_cache_hits = 0;
        }

        std::string prev_user_tail;
        std::string prev_assistant_tail;
        std::string loaded_model = get_loaded_model_path();

        std::string clean_epub_accumulator;
        bool any_epub_seg = false;

        for (size_t i = 0; i < chunks.size(); ++i) {
            if (m_cancel_requested.load(std::memory_order_acquire)) break;

            {
                std::lock_guard<std::mutex> lock(m_chunk_mutex);
                m_current_chunk = i + 1;
            }

            std::string epub_marker;
            std::string pure_text_for_ai = chunks[i];
            bool is_single_epub_seg = extract_single_epub_marker(chunks[i], epub_marker, pure_text_for_ai);
            if (is_single_epub_seg) any_epub_seg = true;

            std::string sys_prompt = build_system_prompt(opts, pure_text_for_ai, glossary);
            uint64_t chunk_hash = fnv1a_64(loaded_model + "|" + sys_prompt + "|" + pure_text_for_ai);

            if (opts.enable_tm_cache && !opts.is_retry) {
                std::string cached_translation;
                {
                    std::lock_guard<std::mutex> lock(m_tm_mutex);
                    auto it = m_tm_cache.find(chunk_hash);
                    if (it != m_tm_cache.end()) {
                        cached_translation = it->second;
                    }
                }
                if (!cached_translation.empty()) {
                    {
                        std::lock_guard<std::mutex> lock(m_output_mutex);
                        if (is_single_epub_seg) {
                            std::string entry = epub_marker + " " + cached_translation + "\n\n";
                            clean_epub_accumulator += entry;
                            m_output_buffer = clean_epub_accumulator;
                        }
                        else {
                            m_output_buffer.append(cached_translation);
                            if (i + 1 < chunks.size()) {
                                const std::string& sep = (i < chunk_seps.size() && !chunk_seps[i].empty()) ? chunk_seps[i] : std::string("\n\n");
                                m_output_buffer.append(sep);
                            }
                        }
                        m_output_dirty = true;
                        m_output_revision++;
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_chunk_mutex);
                        m_tm_cache_hits++;
                    }
                    prev_user_tail = pure_text_for_ai.size() > 300 ? pure_text_for_ai.substr(pure_text_for_ai.size() - 300) : pure_text_for_ai;
                    prev_assistant_tail = cached_translation.size() > 300 ? cached_translation.substr(cached_translation.size() - 300) : cached_translation;
                    continue;
                }
            }

            {
                std::lock_guard<std::mutex> lock(m_output_mutex);
                m_current_chunk_buffer.clear();
            }

            infer_chat_msg msgs[4]{};
            size_t msg_count = 0;

            msgs[msg_count].role = "system";
            msgs[msg_count].content = sys_prompt.c_str();
            msg_count++;

            if (opts.enable_continuity && i > 0 && !prev_user_tail.empty() && !prev_assistant_tail.empty()) {
                msgs[msg_count].role = "user";
                msgs[msg_count].content = prev_user_tail.c_str();
                msg_count++;

                msgs[msg_count].role = "assistant";
                msgs[msg_count].content = prev_assistant_tail.c_str();
                msg_count++;
            }

            msgs[msg_count].role = "user";
            msgs[msg_count].content = pure_text_for_ai.c_str();
            msg_count++;

            int32_t effective_max_tokens = (m_is_qwen3.load() && opts.qwen3_deep_think)
                ? std::max(auto_max_tokens, 4096)
                : auto_max_tokens;

            if (m_cancel_requested.load(std::memory_order_acquire)) break;

            m_stop_hit_in_callback.store(false, std::memory_order_release);
            bool dispatched = infer_generate_chat_v2(
                ctx, msgs, msg_count, effective_max_tokens, AIEngine::stream_callback_v2, this
            );

            if (!dispatched &&
                !m_stop_hit_in_callback.load(std::memory_order_acquire)) {
                if (!m_cancel_requested.load(std::memory_order_acquire)) {
                    char err_buf[512] = { 0 };
                    infer_get_last_error(ctx, err_buf, sizeof(err_buf));
                    set_error(std::string("Failed to dispatch chat task: ") + err_buf);
                }
                break;
            }

            std::string completed_chunk;
            {
                std::lock_guard<std::mutex> lock(m_output_mutex);
                completed_chunk = sanitize_thinking_output(m_current_chunk_buffer);
                if (is_single_epub_seg) {
                    std::string chosen = completed_chunk.empty() ? pure_text_for_ai : completed_chunk;
                    clean_epub_accumulator += epub_marker + " " + chosen + "\n\n";
                    m_output_buffer = clean_epub_accumulator;
                    m_output_dirty = true;
                    m_output_revision++;
                }
                else if (i + 1 < chunks.size()) {
                    const std::string& sep = (i < chunk_seps.size() && !chunk_seps[i].empty()) ? chunk_seps[i] : std::string("\n\n");
                    m_output_buffer.append(sep);
                    m_output_dirty = true;
                    m_output_revision++;
                }
            }

            if (!m_cancel_requested.load(std::memory_order_acquire) && !completed_chunk.empty()) {
                if (opts.enable_tm_cache) {
                    save_tm_entry_to_disk(chunk_hash, completed_chunk);
                }
                prev_user_tail = pure_text_for_ai.size() > 300 ? pure_text_for_ai.substr(pure_text_for_ai.size() - 300) : pure_text_for_ai;
                prev_assistant_tail = completed_chunk.size() > 300 ? completed_chunk.substr(completed_chunk.size() - 300) : completed_chunk;
            }
        }

        if (any_epub_seg && !m_cancel_requested.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(m_output_mutex);
            m_output_buffer = clean_epub_accumulator;
            m_sanitized_cache = clean_epub_accumulator;
            m_output_dirty = true;
            m_output_revision++;
        }
    }
    catch (const std::exception& ex) {
        set_error(std::string("Inference worker exception: ") + ex.what());
    }
    catch (...) {
        set_error("Unknown exception in inference worker.");
    }
}

bool AIEngine::stream_callback_v2(const char* piece, size_t len, void* user_data) {
    if (!piece || len == 0 || !user_data) return true;
    AIEngine* engine = static_cast<AIEngine*>(user_data);

    if (engine->m_cancel_requested.load(std::memory_order_acquire) ||
        engine->m_shutting_down.load(std::memory_order_acquire)) {
        return false;
    }

    std::string_view slice(piece, len);

    if (slice == "<|im_end|>" || slice == "<|eot_id|>" ||
        slice == "<|endoftext|>" || slice == "</s>" || slice == "<|end|>") {
        engine->m_stop_hit_in_callback.store(true, std::memory_order_release);
        return false;
    }

    std::lock_guard<std::mutex> lock(engine->m_output_mutex);
    engine->m_output_buffer.append(piece, len);
    engine->m_current_chunk_buffer.append(piece, len);

    static const std::string_view s_stops[] = {
        "<|im_end|>", "<|eot_id|>", "<|endoftext|>", "</s>", "<|end|>"
    };
    for (const auto& stop : s_stops) {
        if (engine->m_current_chunk_buffer.size() >= stop.size() &&
            engine->m_current_chunk_buffer.compare(
                engine->m_current_chunk_buffer.size() - stop.size(), stop.size(), stop) == 0) {
            engine->m_current_chunk_buffer.erase(engine->m_current_chunk_buffer.size() - stop.size());
            if (engine->m_output_buffer.size() >= stop.size() &&
                engine->m_output_buffer.compare(
                    engine->m_output_buffer.size() - stop.size(), stop.size(), stop) == 0) {
                engine->m_output_buffer.erase(engine->m_output_buffer.size() - stop.size());
            }
            engine->m_output_dirty = true;
            engine->m_output_revision++;
            engine->m_stop_hit_in_callback.store(true, std::memory_order_release);
            return false;
        }
    }

    engine->m_token_count.fetch_add(1, std::memory_order_relaxed);
    auto now_t = std::chrono::steady_clock::now();
    double dt = std::chrono::duration<double>(now_t - engine->m_gen_start_time).count();
    if (dt > 0.1) {
        float tps = static_cast<float>(engine->m_token_count.load(std::memory_order_relaxed) / dt);
        engine->m_live_tps.store(tps, std::memory_order_relaxed);
    }

    engine->m_output_dirty = true;
    engine->m_output_revision++;
    return true;
}

void AIEngine::abort() {
    m_cancel_requested.store(true, std::memory_order_release);
    m_abort_load.store(true, std::memory_order_release);
    infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
    if (ctx) {
        infer_abort(ctx);
    }
}

void AIEngine::wait() {
    infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
    if (ctx) {
        infer_wait(ctx);
    }
    if (m_task_thread.joinable()) {
        m_task_thread.join();
    }
}

bool AIEngine::is_generating() const {
    if (m_is_task_running.load(std::memory_order_acquire)) {
        return true;
    }
    if (m_is_loading_model.load(std::memory_order_acquire)) {
        return false;
    }
    infer_ctx* ctx = m_ctx.load(std::memory_order_acquire);
    return ctx ? infer_is_generating(ctx) : false;
}

bool AIEngine::is_loading_model() const {
    return m_is_loading_model.load();
}

bool AIEngine::is_model_loaded() const {
    return m_model_loaded.load();
}

bool AIEngine::is_qwen3_loaded() const {
    return m_is_qwen3.load();
}

bool AIEngine::is_using_gpu() const {
    return m_is_using_gpu.load(std::memory_order_relaxed);
}

std::string AIEngine::get_memory_info() const {
    uint64_t bytes = m_model_size_bytes.load(std::memory_order_relaxed);
    uint32_t ctx = m_active_ctx.load(std::memory_order_relaxed);

    double model_gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    double kv_mb = static_cast<double>(ctx) * 0.035;

    char buf[256];
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "Model VRAM/RAM: %.2f GB | Context Cache: %u tokens (~%d MB)",
            model_gb, ctx, static_cast<int>(kv_mb));
    }
    else if (bytes > 0) {
        std::snprintf(buf, sizeof(buf), "Model VRAM/RAM: %.2f MB | Context Cache: %u tokens (~%d MB)",
            static_cast<double>(bytes) / (1024.0 * 1024.0), ctx, static_cast<int>(kv_mb));
    }
    else {
        std::snprintf(buf, sizeof(buf), "Model VRAM/RAM: Active | Context Cache: %u tokens (~%d MB)",
            ctx, static_cast<int>(kv_mb));
    }
    return std::string(buf);
}

std::string AIEngine::get_hardware_info() const {
    if (m_is_using_gpu.load(std::memory_order_relaxed)) {
        return "Backend: GPU Offload Active (Flash Attention Enabled)";
    }
    else {
        return "Backend: CPU Multi-Threading Mode (No GPU Offload)";
    }
}

std::string AIEngine::get_loaded_model_path() const {
    std::lock_guard<std::mutex> lock(m_output_mutex);
    return m_model_path;
}

bool AIEngine::get_output_text_if_dirty(std::string& out_text, uint64_t& inout_rev) {
    bool is_q3 = m_is_qwen3.load(std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(m_output_mutex);
        if (m_output_revision == inout_rev && !m_output_dirty) {
            return false;
        }

        m_output_dirty = false;
        inout_rev = m_output_revision;
        out_text.assign(m_output_buffer.data(), m_output_buffer.size());
    }

    if (is_q3 || out_text.find("<think>") != std::string::npos) {
        out_text = sanitize_thinking_output(out_text);
    }
    return true;
}

std::string AIEngine::get_output_text() {
    std::lock_guard<std::mutex> lock(m_output_mutex);
    if (m_output_dirty) {
        if (m_is_qwen3.load() || m_output_buffer.find("<think>") != std::string::npos) {
            m_sanitized_cache = sanitize_thinking_output(m_output_buffer);
        }
        else {
            m_sanitized_cache = m_output_buffer;
        }
        m_output_dirty = false;
    }
    return m_sanitized_cache;
}

void AIEngine::clear_output_text() {
    std::lock_guard<std::mutex> lock(m_output_mutex);
    m_output_buffer.clear();
    m_sanitized_cache.clear();
    m_current_chunk_buffer.clear();
    if (m_output_buffer.capacity() > 1048576) m_output_buffer.shrink_to_fit();
    if (m_sanitized_cache.capacity() > 1048576) m_sanitized_cache.shrink_to_fit();
    if (m_current_chunk_buffer.capacity() > 1048576) m_current_chunk_buffer.shrink_to_fit();
    m_output_dirty = false;
    m_output_revision++;

    // Reset Token Counter & Timer
    m_token_count.store(0, std::memory_order_relaxed);
    m_live_tps.store(0.0f, std::memory_order_relaxed);
    m_gen_start_time = std::chrono::steady_clock::now();
}

void AIEngine::get_chunk_progress(size_t& out_current, size_t& out_total, float& out_pct, size_t& out_tm_hits) const {
    std::lock_guard<std::mutex> lock(m_chunk_mutex);
    out_current = m_current_chunk;
    out_total = m_total_chunks;
    out_tm_hits = m_tm_cache_hits;
    out_pct = (m_total_chunks > 0) ? (static_cast<float>(m_current_chunk) / static_cast<float>(m_total_chunks)) : 0.0f;
}

void AIEngine::set_error(const std::string& err) {
    std::lock_guard<std::mutex> lock(m_err_mutex);
    m_last_error = err;
}

void AIEngine::clear_error() {
    std::lock_guard<std::mutex> lock(m_err_mutex);
    m_last_error.clear();
}

std::string AIEngine::get_last_error() const {
    std::lock_guard<std::mutex> lock(m_err_mutex);
    return m_last_error;
}