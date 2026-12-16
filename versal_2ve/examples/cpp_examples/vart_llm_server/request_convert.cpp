/*
 * Copyright (c) 2023-2026 The ggml authors
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 * SPDX-License-Identifier: MIT
 *
 * Derived from llama.cpp tools/server/server-chat.cpp
 * (https://github.com/ggml-org/llama.cpp, commit 0ce8cd11416c8840498e6701bcbe39ad4b858c2b), MIT License.
 * See third_party/llama.cpp/LICENSE.
 */

/**
 * @file request_convert.cpp
 * @brief Convert Responses and Anthropic requests into chat requests.
 */

#include "request_convert.hpp"

#include <cstring>
#include <sstream>

// Taken from llama.cpp tools/server/server-chat.cpp.
json convert_responses_to_chat(const json& response_body) {
  if (!response_body.contains("input") || response_body.at("input").is_null()) missing_param("input");

  const json input_value = response_body.at("input");
  json chatcmpl_body = response_body;
  chatcmpl_body.erase("input");
  chatcmpl_body.erase("previous_response_id");
  std::vector<json> chatcmpl_messages;

  if (response_body.contains("instructions")) {
    const json& instructions = response_body.at("instructions");
    if (!instructions.is_null() && !instructions.is_string()) {
      invalid_type("instructions", instructions, "a string");
    }
    chatcmpl_messages.push_back({
      {"role",    "system"},
      {"content", json_value(response_body, "instructions", std::string())},
    });
    chatcmpl_body.erase("instructions");
  }

  if (input_value.is_string()) {
    // #responses_create-input-text_input
    chatcmpl_messages.push_back({
      {"role",    "user"},
      {"content", input_value},
    });
  } else if (input_value.is_array()) {
    // #responses_create-input-input_item_list

    static auto exists_and_is_array = [](const json& j, const char * key) -> bool {
      return j.contains(key) && j.at(key).is_array();
    };
    static auto exists_and_is_string = [](const json& j, const char * key) -> bool {
      return j.contains(key) && j.at(key).is_string();
    };

    for (size_t item_index = 0; item_index < input_value.size(); ++item_index) {
      json item = input_value.at(item_index);
      const std::string item_param = "input[" + std::to_string(item_index) + "]";
      if (!item.is_object()) invalid_type(item_param, item, "an object");
      bool merge_prev = !chatcmpl_messages.empty() && chatcmpl_messages.back().value("role", "") == "assistant";

      if (exists_and_is_string(item, "content")) {
        // #responses_create-input-input_item_list-input_message-content-text_input
        // Only "Input message" contains item["content"]::string
        // After converting item["content"]::string to item["content"]::array,
        // we can treat "Input message" as sum of "Item-Input message" and "Item-Output message"
        item["content"] = json::array({
          json {
            {"text", item.at("content")},
            {"type", "input_text"}
          }
        });
      }

      if (exists_and_is_array(item, "content") &&
        exists_and_is_string(item, "role") &&
        (item.at("role") == "user" ||
          item.at("role") == "system" ||
          item.at("role") == "developer")
      ) {
        // #responses_create-input-input_item_list-item-input_message
        std::vector<json> chatcmpl_content;

        const json& content = item.at("content");
        for (size_t part_index = 0; part_index < content.size(); ++part_index) {
          const json& input_item = content.at(part_index);
          const std::string part_param = item_param + ".content[" + std::to_string(part_index) + "]";
          if (!input_item.is_object()) invalid_type(part_param, input_item, "an object");
          const std::string type = require_string(input_item, "type", part_param + ".type");

          if (type == "input_text") {
            chatcmpl_content.push_back({
              {"text", require_string(input_item, "text", part_param + ".text")},
              {"type", "text"},
            });
          } else if (type == "input_image") {
            // While `detail` is marked as required,
            // it has default value("auto") and can be omitted.

            if (!input_item.contains("image_url")) missing_param(part_param + ".image_url");
            chatcmpl_content.push_back({
              {"image_url", json {
                {"url", input_item.at("image_url")}
              }},
              {"type", "image_url"},
            });
          } else if (type == "input_file") {
            unsupported_value(part_param + ".type", type, "Only 'input_text' is supported.");
          } else {
            invalid_value(part_param + ".type", type, "'input_text', 'input_image', and 'input_file'");
          }
        }

        if (item.contains("type")) {
          item.erase("type");
        }
        if (item.contains("status")) {
          item.erase("status");
        }
        item["content"] = chatcmpl_content;

        chatcmpl_messages.push_back(item);
      } else if (exists_and_is_string(item, "role") &&
        item.at("role") == "assistant" &&
        (!item.contains("type") ||
          (exists_and_is_string(item, "type") && item.at("type") == "message"))
      ) {
        // #responses_create-input-input_item_list-item-output_message
        auto chatcmpl_content = json::array();

        // Handle both string content and array content
        if (item.contains("content") && item.at("content").is_string()) {
          // String content - convert to text content part
          chatcmpl_content.push_back({
            {"text", item.at("content")},
            {"type", "text"},
          });
        } else if (exists_and_is_array(item, "content")) {
          // Array content - process each item
          const json& content = item.at("content");
          for (size_t part_index = 0; part_index < content.size(); ++part_index) {
            const json& output_text = content.at(part_index);
            const std::string part_param = item_param + ".content[" + std::to_string(part_index) + "]";
            if (!output_text.is_object()) invalid_type(part_param, output_text, "an object");
            const std::string type = require_string(output_text, "type", part_param + ".type");
            if (type == "output_text" || type == "input_text") {
              // Accept both output_text and input_text (string content gets converted to input_text)
              chatcmpl_content.push_back({
                {"text", require_string(output_text, "text", part_param + ".text")},
                {"type", "text"},
              });
            } else if (type == "refusal") {
              chatcmpl_content.push_back({
                {"refusal", require_string(output_text, "refusal", part_param + ".refusal")},
                {"type", "refusal"},
              });
            } else {
              invalid_value(part_param + ".type", type, "'output_text' and 'refusal'");
            }
          }
        }

        if (merge_prev) {
          auto& prev_msg = chatcmpl_messages.back();
          if (!exists_and_is_array(prev_msg, "content")) {
            prev_msg["content"] = json::array();
          }
          auto& prev_content = prev_msg["content"];
          prev_content.insert(prev_content.end(), chatcmpl_content.begin(), chatcmpl_content.end());
        } else {
          item.erase("status");
          item.erase("type");
          item["content"] = chatcmpl_content;
          chatcmpl_messages.push_back(item);
        }
      } else if (exists_and_is_string(item, "arguments") &&
        exists_and_is_string(item, "call_id") &&
        exists_and_is_string(item, "name") &&
        exists_and_is_string(item, "type") &&
        item.at("type") == "function_call"
      ) {
        // #responses_create-input-input_item_list-item-function_tool_call
        json tool_call = {
          {"function", json {
            {"arguments", item.at("arguments")},
            {"name",      item.at("name")},
          }},
          {"id",   item.at("call_id")},
          {"type", "function"},
        };

        if (merge_prev) {
          auto& prev_msg = chatcmpl_messages.back();
          if (!exists_and_is_array(prev_msg, "tool_calls")) {
            prev_msg["tool_calls"] = json::array();
          }
          prev_msg["tool_calls"].push_back(tool_call);
        } else {
          chatcmpl_messages.push_back(json {
            {"role",       "assistant"},
            {"tool_calls", json::array({tool_call})}
          });
        }
      } else if (exists_and_is_string(item, "call_id") &&
        (exists_and_is_string(item, "output") || exists_and_is_array(item, "output")) &&
        exists_and_is_string(item, "type") &&
        item.at("type") == "function_call_output"
      ) {
        // #responses_create-input-input_item_list-item-function_tool_call_output
        if (item.at("output").is_string()) {
          chatcmpl_messages.push_back(json {
            {"content",      item.at("output")},
            {"role",         "tool"},
            {"tool_call_id", item.at("call_id")},
          });
        } else {
          json chatcmpl_outputs = item.at("output");
          for (size_t output_index = 0; output_index < chatcmpl_outputs.size(); ++output_index) {
            json& chatcmpl_output = chatcmpl_outputs.at(output_index);
            const std::string output_param = item_param + ".output[" + std::to_string(output_index) + "]";
            if (!chatcmpl_output.is_object()) invalid_type(output_param, chatcmpl_output, "an object");
            const std::string type = require_string(chatcmpl_output, "type", output_param + ".type");
            if (type != "input_text" && type != "input_image") {
              invalid_value(output_param + ".type", type, "'input_text' and 'input_image'");
            }
            if (type == "input_text") {
              chatcmpl_output["type"] = "text";
            } else if (type == "input_image") {
              if (!chatcmpl_output.contains("image_url")) missing_param(output_param + ".image_url");
              chatcmpl_output["type"] = "image_url";
              chatcmpl_output["image_url"] = json {
                {"url", chatcmpl_output.at("image_url")}
              };
            }
          }
          chatcmpl_messages.push_back(json {
            {"content",      chatcmpl_outputs},
            {"role",         "tool"},
            {"tool_call_id", item.at("call_id")},
          });
        }
      } else if (exists_and_is_array(item, "summary") &&
        exists_and_is_string(item, "type") &&
        item.at("type") == "reasoning") {
        // #responses_create-input-input_item_list-item-reasoning

        if (!item.contains("content")) missing_param(item_param + ".content");
        if (!item.at("content").is_array()) invalid_type(item_param + ".content", item.at("content"), "an array");
        if (item.at("content").empty()) {
          throw RequestError("Invalid '" + item_param + ".content': empty array. Expected an array with minimum "
                             "length 1, but got an empty array instead.", item_param + ".content", "empty_array");
        }
        if (!item.at("content")[0].is_object()) {
          invalid_type(item_param + ".content[0]", item.at("content")[0], "an object");
        }
        require_string(item.at("content")[0], "text", item_param + ".content[0].text");

        if (merge_prev) {
          auto& prev_msg = chatcmpl_messages.back();
          prev_msg["reasoning_content"] = item.at("content")[0].at("text");
        } else {
          chatcmpl_messages.push_back(json {
            {"role", "assistant"},
            {"content", json::array()},
            {"reasoning_content", item.at("content")[0].at("text")},
          });
        }
      } else if (exists_and_is_string(item, "role")) {
        invalid_value(item_param + ".role", item.at("role"), "'assistant', 'system', 'developer', and 'user'");
      } else {
        throw RequestError("Invalid '" + item_param + "': not a supported input item.", item_param, "invalid_value");
      }
    }
  } else {
    invalid_type("input", input_value, "a string or an array");
  }

  chatcmpl_body["messages"] = chatcmpl_messages;

  if (response_body.contains("tools")) {
    if (!response_body.at("tools").is_array()) invalid_type("tools", response_body.at("tools"), "an array");
    std::vector<json> chatcmpl_tools;
    for (json resp_tool : response_body.at("tools")) {
      json chatcmpl_tool;

      const std::string type = json_value(resp_tool, "type", std::string());
      if (type != "function") {
        // Non-function Responses tools have no Chat Completions equivalent.
        continue;
      }
      resp_tool.erase("type");
      chatcmpl_tool["type"] = "function";

      if (!resp_tool.contains("strict")) {
        resp_tool["strict"] = true;
      }
      chatcmpl_tool["function"] = resp_tool;
      chatcmpl_tools.push_back(chatcmpl_tool);
    }
    chatcmpl_body.erase("tools");
    if (!chatcmpl_tools.empty()) {
      chatcmpl_body["tools"] = chatcmpl_tools;
    }
  }

  if (response_body.contains("max_output_tokens")) {
    chatcmpl_body.erase("max_output_tokens");
    chatcmpl_body["max_tokens"] = response_body["max_output_tokens"];
  }

  if (response_body.contains("reasoning")) {
    // Only "effort" is handled so far
    const json& reasoning = response_body.at("reasoning");
    if (reasoning.contains("effort")) {
      chatcmpl_body["reasoning_effort"] = reasoning.at("effort");
    }
    chatcmpl_body.erase("reasoning");
  }

  return chatcmpl_body;
}

// Edits the cch section of an "x-anthropic-billing-header" system prompt.
// Does nothing to any other prompt.
//
// This is a claude message with a "cch=ef01a" attribute that breaks prefix caching.
// The cch stamp is a whitebox end-to-end integrity hint. It's not meaningful as a
// system prompt data, but its presence means the prefix
// cache will not get past it: It changes on each request.
//
// Reference: https://github.com/ggml-org/llama.cpp/pull/21793
// Example header:
// ```
// x-anthropic-billing-header: cc_version=2.1.101.e51; cc_entrypoint=cli; cch=a5145;You are Claude Code, Anthropic's official CLI for Claude.
//                                                                            ^^^^^
// ```
// Taken from llama.cpp tools/server/server-chat.cpp.
static void normalize_anthropic_billing_header(std::string& system_text) {
  if (system_text.rfind("x-anthropic-billing-header:", 0) != 0) {
    return;
  }

  const size_t header_prefix_length = strlen("x-anthropic-billing-header:");
  const size_t cch_length = 5;
  const size_t index_cch = system_text.find("cch=", header_prefix_length);
  if (index_cch == std::string::npos) {
    return;
  }

  const size_t index_replace = index_cch + 4;
  if (index_replace + cch_length < system_text.length() && system_text[index_replace + cch_length] == ';') {
    for (size_t i = 0; i < cch_length; ++i) {
      system_text[index_replace + i] = 'f';
    }
  } else {
  }
}

// Taken from llama.cpp tools/server/server-chat.cpp.
json convert_anthropic_to_chat(const json& body) {
  json oai_body;

  // Convert system prompt
  json oai_messages = json::array();
  auto system_param = json_value(body, "system", json());
  if (!system_param.is_null()) {
    std::string system_content;

    if (system_param.is_string()) {
      system_content = system_param.get<std::string>();
      normalize_anthropic_billing_header(system_content);
    } else if (system_param.is_array()) {
      for (const auto& block : system_param) {
        if (json_value(block, "type", std::string()) == "text") {
          auto system_text = json_value(block, "text", std::string());
          normalize_anthropic_billing_header(system_text);
          system_content += system_text;
        }
      }
    }

    oai_messages.push_back({
      {"role", "system"},
      {"content", system_content}
    });
  }

  // Convert messages
  if (!body.contains("messages") || body.at("messages").is_null()) missing_param("messages");
  const json& messages = body.at("messages");
  if (!messages.is_array()) invalid_type("messages", messages, "an array");
  if (messages.is_array()) {
    for (const auto& msg : messages) {
      std::string role = json_value(msg, "role", std::string());

      if (!msg.contains("content")) {
        if (role == "assistant") {
          continue;
        }
        oai_messages.push_back(msg);
        continue;
      }

      const json& content = msg.at("content");

      if (content.is_string()) {
        oai_messages.push_back(msg);
        continue;
      }

      if (!content.is_array()) {
        oai_messages.push_back(msg);
        continue;
      }

      json tool_calls = json::array();
      json converted_content = json::array();
      json tool_results = json::array();
      std::string reasoning_content;
      bool has_tool_calls = false;

      for (const auto& block : content) {
        std::string type = json_value(block, "type", std::string());

        if (type == "text") {
          converted_content.push_back(block);
        } else if (type == "thinking") {
          reasoning_content += json_value(block, "thinking", std::string());
        } else if (type == "image") {
          json source = json_value(block, "source", json::object());
          std::string source_type = json_value(source, "type", std::string());

          if (source_type == "base64") {
            std::string media_type = json_value(source, "media_type", std::string("image/jpeg"));
            std::string data = json_value(source, "data", std::string());
            std::ostringstream ss;
            ss << "data:" << media_type << ";base64," << data;

            converted_content.push_back({
              {"type", "image_url"},
              {"image_url", {
                {"url", ss.str()}
              }}
            });
          } else if (source_type == "url") {
            std::string url = json_value(source, "url", std::string());
            converted_content.push_back({
              {"type", "image_url"},
              {"image_url", {
                {"url", url}
              }}
            });
          }
        } else if (type == "tool_use") {
          tool_calls.push_back({
            {"id", json_value(block, "id", std::string())},
            {"type", "function"},
            {"function", {
              {"name", json_value(block, "name", std::string())},
              {"arguments", json_value(block, "input", json::object()).dump()}
            }}
          });
          has_tool_calls = true;
        } else if (type == "tool_result") {
          std::string tool_use_id = json_value(block, "tool_use_id", std::string());

          auto result_content = json_value(block, "content", json());
          if (result_content.is_string()) {
            tool_results.push_back({
              {"role", "tool"},
              {"tool_call_id", tool_use_id},
              {"content", result_content.get<std::string>()}
            });
          } else if (result_content.is_array()) {
            // Single-pass: build both text and content_parts, decide format at the end
            std::string result_text;
            json content_parts = json::array();
            bool has_images = false;

            for (const auto& c : result_content) {
              std::string c_type = json_value(c, "type", std::string());
              if (c_type == "text") {
                std::string text = json_value(c, "text", std::string());
                result_text += text;
                content_parts.push_back({
                  {"type", "text"},
                  {"text", text}
                });
              } else if (c_type == "image") {
                has_images = true;
                json source = json_value(c, "source", json::object());
                std::string source_type = json_value(source, "type", std::string());
                if (source_type == "base64") {
                  std::string media_type = json_value(source, "media_type", std::string("image/jpeg"));
                  std::string data = json_value(source, "data", std::string());
                  std::string url = "data:" + media_type + ";base64," + data;
                  content_parts.push_back({
                    {"type", "image_url"},
                    {"image_url", {{"url", url}}}
                  });
                } else if (source_type == "url") {
                  content_parts.push_back({
                    {"type", "image_url"},
                    {"image_url", {{"url", json_value(source, "url", std::string())}}}
                  });
                }
              }
            }

            if (!has_images) {
              // Text-only: collapse to a plain string for maximum compatibility
              tool_results.push_back({
                {"role", "tool"},
                {"tool_call_id", tool_use_id},
                {"content", result_text}
              });
            } else {
              // Mixed or image-only: use array content parts (OpenAI multimodal tool format)
              tool_results.push_back({
                {"role", "tool"},
                {"tool_call_id", tool_use_id},
                {"content", content_parts}
              });
            }
          } else {
            tool_results.push_back({
              {"role", "tool"},
              {"tool_call_id", tool_use_id},
              {"content", ""}
            });
          }
        }
      }

      if (!converted_content.empty() || has_tool_calls || !reasoning_content.empty()) {
        json new_msg = {{"role", role}};
        if (!converted_content.empty()) {
          new_msg["content"] = converted_content;
        } else if (has_tool_calls || !reasoning_content.empty()) {
          new_msg["content"] = "";
        }
        if (!tool_calls.empty()) {
          new_msg["tool_calls"] = tool_calls;
        }
        if (!reasoning_content.empty()) {
          new_msg["reasoning_content"] = reasoning_content;
        }
        oai_messages.push_back(new_msg);
      }

      for (const auto& tool_msg : tool_results) {
        oai_messages.push_back(tool_msg);
      }
    }
  }

  oai_body["messages"] = oai_messages;

  // Convert tools
  if (body.contains("tools")) {
    const json& tools = body.at("tools");
    if (tools.is_array()) {
      json oai_tools = json::array();
      for (const auto& tool : tools) {
        oai_tools.push_back({
          {"type", "function"},
          {"function", {
            {"name", json_value(tool, "name", std::string())},
            {"description", json_value(tool, "description", std::string())},
            {"parameters", tool.contains("input_schema") ? tool.at("input_schema") : json::object()}
          }}
        });
      }
      oai_body["tools"] = oai_tools;
    }
  }

  // Convert tool_choice
  if (body.contains("tool_choice")) {
    const json& tc = body.at("tool_choice");
    if (tc.is_object()) {
      std::string type = json_value(tc, "type", std::string());
      if (type == "auto") {
        oai_body["tool_choice"] = "auto";
      } else if (type == "any" || type == "tool") {
        oai_body["tool_choice"] = "required";
      }
    }
  }

  // Convert stop_sequences to stop
  if (body.contains("stop_sequences")) {
    oai_body["stop"] = body.at("stop_sequences");
  }

  // Handle max_tokens (required in Anthropic, but we're permissive)
  if (body.contains("max_tokens")) {
    oai_body["max_tokens"] = body.at("max_tokens");
  } else {
    oai_body["max_tokens"] = 4096;
  }

  // Pass through common params
  for (const auto& key : {"temperature", "top_p", "top_k", "stream", "chat_template_kwargs"}) {
    if (body.contains(key)) {
      oai_body[key] = body.at(key);
    }
  }

  // Handle Anthropic-specific thinking param
  if (body.contains("thinking")) {
    json thinking = json_value(body, "thinking", json::object());
    std::string thinking_type = json_value(thinking, "type", std::string());
    if (thinking_type == "enabled") {
      int budget_tokens = json_value(thinking, "budget_tokens", 10000);
      oai_body["thinking_budget_tokens"] = budget_tokens;
    }
  }

  // Handle Anthropic-specific metadata param
  if (body.contains("metadata")) {
    json metadata = json_value(body, "metadata", json::object());
    std::string user_id = json_value(metadata, "user_id", std::string());
    if (!user_id.empty()) {
      oai_body["__metadata_user_id"] = user_id;
    }
  }

  return oai_body;
}
