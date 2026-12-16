// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT License.

#pragma once

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string_view>
#include <filesystem>
#include "nlohmann/json.hpp"

#include "tokenizer_common.h"

namespace llm_tokenizer::internal {

enum class TokenType {
  kUnknown, kUnigram, kBPE, kWordPiece
};

constexpr std::pair<const char*, TokenType> kTokenizerDict[] = {
  {"PreTrainedTokenizer", TokenType::kBPE},
  {"CLIPTokenizer", TokenType::kBPE},
  {"WhisperTokenizer", TokenType::kBPE},
  {"GemmaTokenizer", TokenType::kBPE},
  {"InternLM2Tokenizer", TokenType::kBPE},  // InternLM2 uses BPE (same as Llama)
  {"LlamaTokenizer", TokenType::kBPE},
  {"Phi3Tokenizer", TokenType::kBPE},
  {"CodeLlamaTokenizer", TokenType::kBPE},
  {"CodeGenTokenizer", TokenType::kBPE},
  {"GPT2Tokenizer", TokenType::kBPE},
  {"Qwen2Tokenizer", TokenType::kBPE},
  {"Qwen3_5Tokenizer", TokenType::kBPE},
  {"BaichuanTokenizer", TokenType::kBPE},
  {"GPTNeoXTokenizer", TokenType::kBPE},
  {"TokenizersBackend", TokenType::kBPE},

  // HuggingFace Transformers v5 backend class names
  {"TokenizersBackend", TokenType::kBPE},
  {"PythonBackend", TokenType::kBPE},
  {"MistralCommonBackend", TokenType::kBPE},
  {"SentencePieceBackend", TokenType::kUnigram},

  {"", TokenType::kUnigram},
  {"T5Tokenizer", TokenType::kUnigram},
  {"ChatGLMTokenizer", TokenType::kUnigram},
  {"XLMRobertaTokenizer", TokenType::kUnigram},
  {"MarianTokenizer", TokenType::kUnigram},
  {"DebertaV2Tokenizer", TokenType::kUnigram},

  {"BertTokenizer", TokenType::kWordPiece}
};


// TokenJsonConfig: Handles loading and parsing of JSON configuration files for tokenizers
class TokenJsonConfig final {
 public:
  static constexpr const char* kDefaultVocabFile = "tokenizer.json";

  TokenJsonConfig() {}
  ~TokenJsonConfig() {}
  using json = nlohmann::json;
  std::shared_ptr<json> added_tokens_decoder;

 public:
  OrtxStatus AppendModuleJson(json& json_config) {
    auto iter = module_json_.find(tokenizer_class_);
    if (iter != module_json_.end()) {
      json json_module = json::parse(iter->second, nullptr, false, true);
      if (json_module.is_discarded()) {
        return OrtxStatus(kOrtxErrorInternal, "Failed to parse tokenizer module json.");
      }
      json_config.update(json_module);
    }

    return {};
  }

  OrtxStatus ParseTokensFromConfig(const json& json_config) {
    if (tokenizer_class_.empty()) {
      // Only the legacy fairseq/xlm-roberta tokenizer config doesn't have tokenizer_class.
      // Add ugly hack to handle it.
      add_bos_token_ = true;
      add_eos_token_ = true;
      bos_token_ = "<s>";
      eos_token_ = "</s>";
      unk_token_ = "<unk>";
      chat_template_ = ""; // can add default chat template
      return {};
    }

    clean_up_tokenization_spaces_ = json_config.value("clean_up_tokenization_spaces", false);

    auto parse_token = [](const json& config, const std::string& key, std::string& token) {
      auto iter = config.find(key);
      if (iter != config.end() && !iter->is_null()) {
        if (iter->is_object()) {
          token = iter->value("content", "");
        } else {
          token = config.value(key, "");
        }
      }
    };

    parse_token(json_config, "bos_token", bos_token_);
    parse_token(json_config, "eos_token", eos_token_);
    parse_token(json_config, "unk_token", unk_token_);

    chat_template_ = json_config.value("chat_template", "");

    auto pad_iter = json_config.find("pad_token");
    if (pad_iter != json_config.end() && pad_iter->is_string()) {
      pad_token_ = json_config.value("pad_token", "");
    }

    // In Transformers v5, add_bos_token/add_eos_token may be absent from
    // tokenizer_config.json. Use std::optional to distinguish "absent" from
    // "explicitly false" so the caller can apply per-class defaults.
    auto bos_iter = json_config.find("add_bos_token");
    if (bos_iter != json_config.end() && bos_iter->is_boolean()) {
      add_bos_token_ = bos_iter->get<bool>();
      add_bos_token_explicit_ = true;
    } else {
      add_bos_token_ = false;
      add_bos_token_explicit_ = false;
    }

    auto eos_iter = json_config.find("add_eos_token");
    if (eos_iter != json_config.end() && eos_iter->is_boolean()) {
      add_eos_token_ = eos_iter->get<bool>();
      add_eos_token_explicit_ = true;
    } else {
      add_eos_token_ = false;
      add_eos_token_explicit_ = false;
    }
    return {};
  }

  OrtxStatus OpenVocabFile(std::unique_ptr<std::istream>& vocab_stream) const {
    auto ifs = std::make_unique<std::ifstream>(vocab_path_);
    if (!ifs->is_open()) {
      return OrtxStatus(extError_t::kOrtxErrorInvalidArgument, vocab_path_ + ": does not exist.");
    }
    vocab_stream = std::move(ifs);
    return {};
  }

  OrtxStatus Load(const std::string& json_path) {
    if (json_path.empty()) {
      return OrtxStatus(kOrtxErrorInvalidArgument, "json_path is empty.");
    }

    std::filesystem::path tok_dir(json_path);
    std::filesystem::path vocab_path(json_path);
    std::filesystem::path tok_path_obj(json_path);
    if (std::filesystem::is_directory(tok_path_obj)) {
      vocab_path = tok_dir / kDefaultVocabFile;
    } else {
      if (!std::filesystem::exists(tok_path_obj)) {
        return OrtxStatus(kOrtxErrorInvalidFile, "Invalid file: " + tok_path_obj.string());
      }

      auto parent = tok_path_obj.parent_path();
      tok_dir = parent.empty() ? std::filesystem::path(".") : parent;
    }

    auto config_path = tok_dir / "tokenizer_config.json";
    std::ifstream ifs(config_path);
    if (!ifs.is_open()) {
      return OrtxStatus(kOrtxErrorInvalidFile, "Failed to open a json file: " + config_path.string());
    }

    json json_config = json::parse(ifs, nullptr, false, true);
    if (json_config.is_discarded()) {
      return OrtxStatus(kOrtxErrorInvalidArgument, "Failed to parse config json.");
    }

    // Check if "chat_template" attribute in tokenizer_config.json is missing or empty
    if (json_config.find("chat_template") == json_config.end()) {
        // Check for chat_template.jinja file
        auto jinja_path = tok_dir / "chat_template.jinja";
        std::ifstream jinjafs(jinja_path);
        if (jinjafs.is_open()) {
          std::stringstream buffer;
          buffer << jinjafs.rdbuf();

          // Inject into json_config
          json_config["chat_template"] = buffer.str();
        } else {
          // Check for chat_template.json file
          auto tmpl_path = tok_dir / "chat_template.json";
          std::ifstream chatfs(tmpl_path);
          if (chatfs.is_open()) {
            json chat_config = json::parse(chatfs, nullptr, false, true);

            // Inject chat_template value into json_config
            json_config["chat_template"] = chat_config.value("chat_template", "");
          }
        }
    }

    LoadAddedTokensDecoder(json_config);

    auto module_cfg = tok_dir / "tokenizer_module.json";
    if (std::filesystem::exists(module_cfg)) {
      std::ifstream module_ifs(module_cfg);
      json json_module = json::parse(module_ifs, nullptr, false, true);
      if (json_module.is_discarded()) {
        return OrtxStatus(kOrtxErrorInvalidArgument, "Failed to parse tokenizer module json.");
      }
      LoadAddedTokens(json_module);
      json_config.update(json_module);
    }

    model_max_length_ = json_config.value("model_max_length", 1e+30);
    std::string tiktoken_file;
    auto tiktoken_status = ReadOptionalStringField(json_config, "tiktoken_file", tiktoken_file);
    if (!tiktoken_status.IsOk()) {
      return tiktoken_status;
    }
    if (!tiktoken_file.empty()) {
      if (!ResolveEnclosedFile(tok_dir, tiktoken_file, vocab_path_)) {
        return OrtxStatus(kOrtxErrorInvalidFile, "Invalid file: " + tiktoken_file);
      }
    } else {
      if (std::filesystem::exists(vocab_path)) {
        vocab_path_ = vocab_path.string();
      } else {
        return OrtxStatus(kOrtxErrorInvalidFile, "Invalid file: " + vocab_path.string());
      }
    }

    tokenizer_class_ = json_config.value("tokenizer_class", "");
    auto status = AppendModuleJson(json_config);
    if (!status.IsOk()) {
      return status;
    }
    return ParseTokensFromConfig(json_config);
  }

  const std::string& GetVocabDataFile() const { return vocab_path_; }

  // Peek at the tokenizer.json to determine the actual model type.
  // Returns "BPE", "Unigram", "WordPiece", etc., or empty string on failure.
  std::string PeekModelType() const {
    std::unique_ptr<std::istream> vocab_stream;
    auto status = const_cast<TokenJsonConfig*>(this)->OpenVocabFile(vocab_stream);
    if (!status.IsOk()) {
      return "";
    }
    json tok_json = json::parse(*vocab_stream, nullptr, false, true);
    if (tok_json.is_discarded()) {
      return "";
    }
    auto model_node = tok_json.find("model");
    if (model_node == tok_json.end()) {
      return "";
    }
    auto type_node = model_node->find("type");
    if (type_node == model_node->end() || !type_node->is_string()) {
      return "";
    }
    return type_node->get<std::string>();
  }

 public:
  bool add_bos_token_{};
  bool add_eos_token_{};
  // Track whether add_bos/eos_token were explicitly set in the config.
  // In Transformers v5, these fields are no longer saved in tokenizer_config.json.
  bool add_bos_token_explicit_{};
  bool add_eos_token_explicit_{};
  bool clean_up_tokenization_spaces_{};
  double model_max_length_{};

  std::string tokenizer_class_;
  std::string bos_token_;
  std::string eos_token_;
  std::string unk_token_;
  std::string pad_token_;

  std::string chat_template_;

  AddedTokenMap added_tokens_;

  static AddedToken ParseAddedToken(const json& token) {
    AddedToken added_token;
    added_token.id_ = token.value("id", 0);
    added_token.token_type_ = token.value("__type", "");
    added_token.content_ = token.value("content", "");
    added_token.lstrip_ = token.value("lstrip", false);
    added_token.normalized_ = token.value("normalized", false);
    added_token.rstrip_ = token.value("rstrip", false);
    added_token.single_word_ = token.value("single_word", false);
    added_token.special_ = token.value("special", false);
    return added_token;
  }

  static TokenType GetTokenType(const std::string& tok) {
    static const std::unordered_map<std::string_view, TokenType> dict {
        std::begin(kTokenizerDict), std::end(kTokenizerDict) };

    std::string_view tok_class(tok);
    auto pos = tok_class.find("Fast");
    if (pos != std::string_view::npos && pos + 4 == tok_class.size()) {
      tok_class.remove_suffix(4);
    }

    auto iter = dict.find(tok_class);
    return iter == dict.end() ? TokenType::kUnknown : iter->second;
  }

 private:
  static OrtxStatus ReadOptionalStringField(const json& config, const char* key, std::string& out) {
    out.clear();
    auto iter = config.find(key);
    if (iter == config.end() || iter->is_null()) {
      return {};
    }
    if (!iter->is_string()) {
      return OrtxStatus(kOrtxErrorInvalidArgument, std::string(key) + " must be a string.");
    }
    out = iter->get<std::string>();
    return {};
  }

  // rel_path must be relative, without "..", and resolve (symlinks followed) to a regular file inside dir.
  static bool ResolveEnclosedFile(const std::filesystem::path& dir, const std::string& rel_path,
                                  std::string& resolved) {
    const std::filesystem::path rel(rel_path);
    if (rel_path.empty() || rel_path.find('\0') != std::string::npos || rel.has_root_path()) {
      return false;
    }
    for (const auto& part : rel) {
      if (part == "..") {
        return false;
      }
    }
    std::error_code ec;
    const auto base = std::filesystem::canonical(dir, ec);
    if (ec) {
      return false;
    }
    const auto file = std::filesystem::canonical(base / rel, ec);
    if (ec || !std::filesystem::is_regular_file(file, ec)) {
      return false;
    }
    if (std::mismatch(base.begin(), base.end(), file.begin(), file.end()).first != base.end()) {
      return false;
    }
    resolved = file.string();
    return true;
  }

  void LoadAddedTokensDecoder(const json& json_config) {
    // Preserve config-only tokens without changing tokenizer-module override precedence.
    auto atd_iter = json_config.find("added_tokens_decoder");
    if (atd_iter != json_config.end() && atd_iter->is_object()) {
      added_tokens_decoder = std::make_shared<json>(*atd_iter);
    } else {
      added_tokens_decoder = std::make_shared<json>(json::object());
    }
  }

  void LoadAddedTokens(const json& tok_json) {
    auto added_tokens = tok_json.find("added_tokens");
    if (added_tokens != tok_json.end()) {
      for (const auto& token : *added_tokens) {
        auto tok_extended = ParseAddedToken(token);
        // insert the token into the unordered_map
        added_tokens_.emplace(ustring(tok_extended.content_), tok_extended);
      }
    }
  }

  std::string vocab_path_;
  const std::map<std::string, std::string> module_json_ = {
      {"ChatGLMTokenizer", "{\"add_bos_token\"  : false, \"add_eos_token\": false}"},
      {"T5Tokenizer", "{\"add_bos_token\"  : false, \"add_eos_token\": true}"}};
};

}  // namespace llm_tokenizer::internal
