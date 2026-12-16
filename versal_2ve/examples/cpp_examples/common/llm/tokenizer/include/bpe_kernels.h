// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT License.

#pragma once

#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <functional>
#include <optional>

#include "tokenizer_common.h"
#include "nlohmann/json.hpp"

struct CachedSplitters;  // defined in bpe_kernels.cc

struct BpeModelConf {
  const char* name_{"GPT2"};  // this name may be overridden by the tokenizer's attribute.
  const char* unk_token_{"<|endoftext|>"};
  const char* bos_token_{"<|endoftext|>"};
  const char* eos_token_{"<|endoftext|>"};
  const char* pad_token_{nullptr};

  bool spm_model_{};
  bool add_dummy_prefix_{};
  std::string GetSpecialTokens() const;
};

struct KernelBpeTokenizer {
  using json = nlohmann::json;
  using AddedTokenMap = llm_tokenizer::internal::AddedTokenMap;
  KernelBpeTokenizer(const BpeModelConf& conf);
  ~KernelBpeTokenizer();

  // Standalone C++ API (no ONNX Runtime dependencies)
  OrtxStatus ComputeNoOp(const std::string& input, std::vector<extTokenId_t>& tokenize_output,
                         bool add_special_tokens = true);

  OrtxStatus ComputeLiteral(const std::string& input, std::vector<extTokenId_t>& tokenize_output) const;

  const std::string& ModelName() const { return model_name_; }
  extTokenId_t GetTokenId(const std::string& token) const;
  bool GetAddDummyPrefix() const { return bpe_conf_.get().add_dummy_prefix_; }

 protected:
  using OffsetMappingType = std::list<std::pair<size_t, size_t>>;
  std::vector<int64_t> Tokenize(ustring& input, int64_t max_length, bool compute_offset_mapping,
                                std::list<OffsetMappingType>& offset_map, bool add_special_tokens,
                                bool recognize_added_tokens) const;

  std::vector<int64_t> SpmTokenize(ustring& input, int64_t max_length, bool compute_offset_mapping,
                                   std::list<OffsetMappingType>& offset_map, bool add_special_tokens,
                                   bool recognize_added_tokens) const;

  void CreateUnicodeByteEncoder();
  void CompilePreTokenizer();
  void PrecomputeByteTokenIds();
  void SpmEncodeChar(char32_t c, std::vector<std::pair<uint32_t, uint32_t>>& byte_list) const;

 protected:
  std::string model_name_;
  AddedTokenMap added_tokens_;
  std::reference_wrapper<BpeModelConf const> bpe_conf_;
  std::unique_ptr<llm_tokenizer::internal::BpeModel> bbpe_tokenizer_;

  int64_t padding_length_ = -1;
  uint32_t bos_token_id_{};
  uint32_t eos_token_id_{};
  uint32_t pad_token_id_{};

  std::optional<bool> add_bos_token_;
  std::optional<bool> add_eos_token_;
  std::string unicode_byte_encoder_[256] = {};

  // Pre-computed token IDs for each byte value (avoids per-byte hash lookups in ByteEncode fallback)
  uint32_t byte_token_ids_[256] = {};
  uint32_t byte_encoded_lens_[256] = {};
  bool byte_token_ids_valid_ = false;

  // Pre-computed SPM character token IDs (avoids per-char string alloc + hash lookup in SpmTokenize)
  // spm_token_ids_[i] = vocab_map_[string(1, (char)i)] for raw byte values 0-255
  // spm_underscore_id_ = token ID for ▁ (U+2581, the SPM space replacement character)
  uint32_t spm_token_ids_[256] = {};
  uint32_t spm_underscore_id_ = 0xFFFFFFFF;
  bool spm_token_ids_valid_ = false;

  // Cached compiled pre-tokenizer splitters (compiled once, reused per call via CreateCursor())
  mutable std::unique_ptr<CachedSplitters> cached_splitters_;
  mutable std::once_flag compile_pretokenizer_flag_;
};

struct GPT2Tokenizer : KernelBpeTokenizer {
  GPT2Tokenizer();
};

struct RobertaTokenizer : KernelBpeTokenizer {
  RobertaTokenizer();
};

struct CLIPTokenizer : KernelBpeTokenizer {
  CLIPTokenizer();
};

struct SpmTokenizer : KernelBpeTokenizer {
  SpmTokenizer();
};

class JsonFastTokenizer : public KernelBpeTokenizer {
 public:
  JsonFastTokenizer();
  OrtxStatus Load(const llm_tokenizer::internal::TokenJsonConfig& config);
  OrtxStatus LoadTikTokenBase64(const llm_tokenizer::internal::TokenJsonConfig& config);

 public:
  const auto& GetAddedTokens() const { return added_tokens_; }
  const llm_tokenizer::internal::BpeModel& GetEncoder() const { return *bbpe_tokenizer_; }
  bool IsSpmModel() const { return json_conf_.spm_model_; }

 private:
  std::string TokenBytesToString(std::vector<uint8_t>& bytes);
  void LoadSpmModelParams(const json& tok_json);
  void UpdateTokenizer(const llm_tokenizer::internal::TokenJsonConfig& config, const json& tok_json);

  BpeModelConf json_conf_;
};
