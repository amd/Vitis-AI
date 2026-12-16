/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 ******************************************************************************/
#include <algorithm>
#include <cctype>
#include <csignal>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>

#include <getopt.h>
#include <unistd.h>

#include "vlm_engine.hpp"

namespace {
struct Options {
  std::string config;
  std::string prompt;       // One-shot question; empty starts the interactive session
  std::string image;        // Still image for the one-shot question; empty is text-only
  bool stream = false;
  AppLogLevel log_level = AppLogLevel::WARNING;
  bool help = false;
};

/** @brief Print the command summary. Used for --help and for a usage error. */
void PrintUsage(std::ostream& out) {
  out << R"(
vart_vlm - interactive VLM text generation based on vart::Runner and vart::LlmRunner, 
           with HuggingFace tokenization and configurable sampling. 

  -h, --help                 Print this help
  -c, --config <path>        JSON config (required). model-type selects the model
  -p, --prompt <text>        Run this question once and exit. Omit to start the interactive session
  -i, --image <path>         Still image for the --prompt question. Omit for a text-only question.
                             Requires --prompt
      --stream               Print each decoded piece as it is generated
  -l, --log-level <level>    ERROR, WARNING, INFO, or DEBUG (default: WARNING)

Without --prompt, each turn is two lines on stdin: [image] path, then [question].
A blank image line is a text-only question. A blank question or end of input quits. 
Ctrl+C during generation stops that reply.
)";
}

enum LongOpt { kStream = 256 };

/** @brief Map a log-level word to AppLogLevel. Comparison is case-insensitive. Any other word throws. */
AppLogLevel ParseLogLevel(const std::string& text) {
  std::string upper = text;
  for (char& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (upper == "ERROR") return AppLogLevel::ERROR;
  if (upper == "WARNING") return AppLogLevel::WARNING;
  if (upper == "INFO") return AppLogLevel::INFO;
  if (upper == "DEBUG") return AppLogLevel::DEBUG;
  throw std::runtime_error("log-level must be ERROR, WARNING, INFO, or DEBUG, got '" + text + "'");
}

/** @brief Long name for a short option, so a missing-value error can name the flag. */
const char* OptionName(int opt) {
  switch (opt) {
    case 'c': return "--config";
    case 'p': return "--prompt";
    case 'i': return "--image";
    case 'l': return "--log-level";
    default: return "option";
  }
}

/** @brief ASCII whitespace, so a blank line stays empty on any locale. */
bool IsAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/** @brief True for any character that is not ASCII space. Used by Trim to find the text's ends. */
bool IsNotAsciiSpace(char c) { return !IsAsciiSpace(c); }

/** @brief Drop leading and trailing ASCII space. A whitespace-only line becomes empty. */
std::string Trim(const std::string& text) {
  const auto begin = std::find_if(text.begin(), text.end(), IsNotAsciiSpace);
  const auto end = std::find_if(text.rbegin(), text.rend(), IsNotAsciiSpace).base();
  if (begin >= end) return {};
  return std::string(begin, end);
}

/**
 * @brief Parse argv into Options.
 * Assumes opterr is off so getopt does not print its own message. A missing value, an
 * unknown flag, a leftover positional argument, or a flag combination the modes do not allow
 * throws. The image and question come from stdin after the options, unless --prompt is given.
 */
Options ParseArgs(int argc, char* argv[]) {
  static const option kLongOpts[] = {
      {"help", no_argument, nullptr, 'h'},
      {"config", required_argument, nullptr, 'c'},
      {"prompt", required_argument, nullptr, 'p'},
      {"image", required_argument, nullptr, 'i'},
      {"stream", no_argument, nullptr, kStream},
      {"log-level", required_argument, nullptr, 'l'},
      {nullptr, 0, nullptr, 0},
  };

  Options opt;
  /* opterr off: this function throws, and main prints the message plus the usage text. */
  opterr = 0;
  int parsed = 0;
  while ((parsed = getopt_long(argc, argv, ":hc:p:i:l:", kLongOpts, nullptr)) != -1) {
    switch (parsed) {
      case 'h':
        opt.help = true;
        return opt;
      case 'c':
        opt.config = optarg;
        break;
      case 'p':
        opt.prompt = optarg;
        break;
      case 'i':
        opt.image = optarg;
        break;
      case kStream:
        opt.stream = true;
        break;
      case 'l':
        opt.log_level = ParseLogLevel(optarg);
        break;
      case ':':
        throw std::runtime_error(std::string(OptionName(optopt)) + " requires a value");
      case '?':
        if (optopt != 0) {
          throw std::runtime_error(std::string("unknown option '-") + static_cast<char>(optopt) + "'");
        }
        throw std::runtime_error("unknown option '" + std::string(argv[optind - 1]) + "'");
      default:
        throw std::runtime_error("unknown option");
    }
  }
  if (optind < argc) {
    throw std::runtime_error("unexpected argument '" + std::string(argv[optind]) + "'");
  }
  if (opt.config.empty()) {
    throw std::runtime_error("--config is required");
  }

  const bool hasPrompt = !Trim(opt.prompt).empty();
  if (!opt.image.empty() && !hasPrompt) {
    throw std::runtime_error("--image requires --prompt (-p)");
  }
  return opt;
}

/**
 * @brief Print a prompt on stderr and read one trimmed line.
 * When stdin is not a terminal, the value is echoed after the prompt and a newline ends that
 * line, so each image and question prompt sits on its own line in the transcript. A terminal
 * already shows the typed text, so nothing extra is printed there.
 * @return false on end of input. The session ends without running that turn.
 */
bool ReadLine(const char* prompt, std::string& line) {
  std::cerr << prompt << std::flush;
  std::string raw;
  if (!std::getline(std::cin, raw)) {
    std::cerr << std::endl;
    return false;
  }
  if (!isatty(STDIN_FILENO)) std::cerr << raw << '\n';
  line = Trim(raw);
  return true;
}

/** @brief Set by Ctrl+C. sig_atomic_t so the handler and the cancel callback can share it. */
volatile std::sig_atomic_t g_stopRequested = 0;

/** @brief Record Ctrl+C. The cancel callback reads the flag before the next decode step. */
void RequestStop(int) { g_stopRequested = 1; }

/**
 * @brief Install RequestStop for SIGINT and restore the previous handler on scope exit.
 * A failed install leaves the flag clear, so generation runs to completion.
 */
class StopOnSigInt {
 public:
  StopOnSigInt() {
    g_stopRequested = 0;
    previous_ = std::signal(SIGINT, RequestStop);
  }
  ~StopOnSigInt() {
    if (previous_ != SIG_ERR) std::signal(SIGINT, previous_);
  }
  StopOnSigInt(const StopOnSigInt&) = delete;
  StopOnSigInt& operator=(const StopOnSigInt&) = delete;

 private:
  void (*previous_)(int) = SIG_DFL;
};

/** @brief Cancel check passed to the engine. True once Ctrl+C has been pressed during this turn. */
bool StopRequested() { return g_stopRequested != 0; }

/** @brief Streaming callback: print one decoded piece as it arrives. */
void PrintPiece(const GeneratedToken& token) { std::cout << token.text << std::flush; }

/** @brief Print the "[Response]" line before a generation. */
void PrintResponseHeader() { std::cout << "[Response] " << std::endl << std::flush; }

/**
 * @brief Print one turn's outcome.
 * Streamed pieces are already on stdout, so a streaming run prints only the line break.
 */
void PrintTurn(const GenerationResult& result, const Options& opt) {
  if (opt.stream) {
    std::cout << "\n";
  } else {
    std::cout << result.text << "\n";
  }
  std::cout << "\n";
  std::cout << "Finished With reason: " << FinishReasonName(result.finish_reason) << "\n";
  std::cout << std::format(
      "Prefill: {} tok in {:.1f} ms ({:.1f} tok/s) | Decode: {} tok in {:.1f} ms ({:.1f} tok/s)\n",
      result.stats.prefillTokens, result.stats.prefillTimeMs, result.stats.GetPrefillTokensPerSecond(),
      result.stats.decodeTokens, result.stats.decodeTimeMs, result.stats.GetDecodeTokensPerSecond());
}

}  // namespace

int main(int argc, char* argv[]) {
  /* A bare launch prints help and exits. */
  if (argc < 2) {
    PrintUsage(std::cout);
    return 0;
  }

  /* Parse the command line. A usage error prints the message and the help text. */
  Options opt;
  try {
    opt = ParseArgs(argc, argv);
    if (opt.help) {
      PrintUsage(std::cout);
      return 0;
    }
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    PrintUsage(std::cerr);
    return 1;
  }

  try {
    /* Build the model named by the config, then apply the log level. */
    vart::VlmEngine engine(opt.config);
    engine.SetLogLevel(opt.log_level);

    /* Streaming prints each token's text as it is decoded. The returned text is those pieces joined. */
    TokenCallback onToken;
    if (opt.stream) {
      onToken = PrintPiece;
    }

    /* --prompt: one question, text-only or with --image. Run once and exit. */
    const std::string question = Trim(opt.prompt);
    if (!question.empty()) {
      const vart::VlmPrompt prompt{Trim(opt.image), question};
      PrintResponseHeader();
      GenerationResult result;
      {
        [[maybe_unused]] const StopOnSigInt stopOnSigInt;
        result = engine.Generate(prompt, onToken, StopRequested);
      }
      PrintTurn(result, opt);
      return 0;
    }

    /* Interactive session: each pair of lines is one turn. */
    std::cerr << "\nEnter an image path, then a question. A blank image is text-only. "
                 "A blank question or end of input quits.\n";

    /* Each pair is one turn. Generate starts a new KV cache, so the next turn does not see this reply. */
    while (true) {
      std::cout << "\n----------------------------------------------------------------------\n";
      std::string image;
      if (!ReadLine("[image]> ", image)) break;
      std::string questionLine;
      if (!ReadLine("[question]> ", questionLine) || questionLine.empty()) break;

      const vart::VlmPrompt prompt{image, questionLine};
      PrintResponseHeader();
      GenerationResult result;
      {
        [[maybe_unused]] const StopOnSigInt stopOnSigInt;
        result = engine.Generate(prompt, onToken, StopRequested);
      }
      PrintTurn(result, opt);
    }
  } catch (const std::exception& e) {
    std::cerr << e.what() << std::endl;
    return 1;
  }
  return 0;
}
