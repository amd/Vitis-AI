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
#include "phi3_vision.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/app_logger.hpp"
#include "prompt_builder.hpp"

namespace {

/* The CLIP tower of Phi-3.5-vision takes 336x336 crops. */
constexpr int kCropSize = 336;
/* Each crop gives 144 rows after the 2x2 pooling in the HD transform. */
constexpr int kRowsPerCrop = 144;
/* Pooled rows along one side of a crop. The HD transform adds one sub_GN row after each of them. */
constexpr int kPooledSide = 12;
/* An upper bound on the grid, to reject a mistyped value before a huge canvas is allocated. */
constexpr int kMaxGridSide = 8;

/** @brief Crop count and layout read from the vision graph's pixel_values shape. */
struct PixelLayout {
  int crops = 0;
  bool channelsLast = false;
};

/**
 * @brief Read the crop count and layout from pixel_values. The shape is [crops, 3, 336, 336] (NCHW) or
 * [crops, 336, 336, 3] (NHWC), with an optional leading batch of 1. The global crop is first.
 */
PixelLayout LayoutFromShape(const vart::NpuTensor& tensor) {
  const auto& raw = tensor.get_info().shape;
  std::vector<size_t> shape(raw.begin(), raw.end());
  if (shape.size() == 5 && shape[0] == 1) shape.erase(shape.begin());
  if (shape.size() != 4) {
    throw std::runtime_error("pixel_values must be [crops, 3, 336, 336] or [crops, 336, 336, 3]");
  }
  const size_t side = static_cast<size_t>(kCropSize);
  const bool nchw = shape[1] == 3 && shape[2] == side && shape[3] == side;
  const bool nhwc = shape[3] == 3 && shape[1] == side && shape[2] == side;
  if (nchw == nhwc) {
    throw std::runtime_error("pixel_values must be [crops, 3, 336, 336] or [crops, 336, 336, 3]");
  }
  return PixelLayout{static_cast<int>(shape[0]), nhwc};
}

/**
 * @brief Image rows the decoder reads for a crop grid: (cells + 1) * 144 + 1 + (grid rows + 1) * 12.
 * That is the pooled rows of every crop, the glb_GN row, and the sub_GN rows. A 2x2 grid gives 757.
 */
int ImageRowsForGrid(int gridRows, int gridCols) {
  return (gridRows * gridCols + 1) * kRowsPerCrop + 1 + (gridRows + 1) * kPooledSide;
}

/** @brief Read preprocess-config.crop-grid as [rows, cols]. Absent keeps the 2x2 default. */
void ReadCropGrid(const nlohmann::json& node, int& rows, int& cols) {
  if (!node.is_object() || !node.contains("crop-grid")) return;
  const std::string path = "preprocess-config.crop-grid";
  const nlohmann::json& grid = node.at("crop-grid");
  if (!grid.is_array() || grid.size() != 2 || !grid[0].is_number_integer() || !grid[1].is_number_integer()) {
    throw std::runtime_error(path + " must be two integers: [rows, cols]");
  }
  rows = grid[0].get<int>();
  cols = grid[1].get<int>();
  if (rows < 1 || cols < 1 || rows > kMaxGridSide || cols > kMaxGridSide) {
    throw std::runtime_error(path + " entries must be between 1 and " + std::to_string(kMaxGridSide));
  }
}

}  // namespace

/**
 * @brief Select Phi constants and check them against the loaded graphs.
 * The base constructor has already loaded the graphs. This body runs before any execute.
 * The crop size and the 144 rows per crop are fixed by the Phi-3.5-vision tower and projector.
 * The crop count comes from the vision graph, and the crop grid from JSON must match it.
 */
Phi3Vision::Phi3Vision(const VlmConfig& config) : VlmModel(config) {
  if (config_.modelType != "phi3.5-vision") {
    throw std::runtime_error("Phi3Vision does not support model-type '" + config_.modelType + "'");
  }
  if (config_.tokenizer.promptFormat != "phi3") {
    throw std::runtime_error("tokenizer-config.prompt-format must be phi3");
  }
  if (!config_.preprocess.is_object()) {
    throw std::runtime_error("preprocess-config is missing");
  }
  /* Mean, std, and the crop grid come from preprocess-config. The crop count comes from the vision graph. */
  ReadChannelStats(config_.preprocess, "image-mean", "preprocess-config", spec_.mean);
  ReadChannelStats(config_.preprocess, "image-std", "preprocess-config", spec_.stdev);
  ReadCropGrid(config_.preprocess, spec_.gridRows, spec_.gridCols);

  pixelName_ = config_.vision.Input("pixel-values");
  const PixelLayout layout = LayoutFromShape(vision_graph_.Input(pixelName_));
  channelsLast_ = layout.channelsLast;
  crops_ = layout.crops;
  const int expectedCrops = spec_.gridRows * spec_.gridCols + 1;
  if (crops_ != expectedCrops) {
    throw std::runtime_error("pixel_values holds " + std::to_string(crops_) + " crops, but crop-grid [" +
                             std::to_string(spec_.gridRows) + ", " + std::to_string(spec_.gridCols) +
                             "] needs " + std::to_string(expectedCrops) + " (one global crop plus the grid)");
  }

  /* hiddenSize_ is positive here: VlmModel rejects a zero width and checks that the vision output's last
   * dimension equals it, so this division gives whole rows. */
  imageRows_ = ImageRowsForGrid(spec_.gridRows, spec_.gridCols);
  const size_t featureRows = vision_graph_.Output(featureName_).get_info().size / static_cast<size_t>(hiddenSize_);
  if (featureRows != static_cast<size_t>(imageRows_)) {
    throw std::runtime_error("Phi-3.5-vision features must be " + std::to_string(imageRows_) + " rows for crop-grid [" +
                             std::to_string(spec_.gridRows) + ", " + std::to_string(spec_.gridCols) + "]; '" +
                             featureName_ + "' has " + std::to_string(featureRows));
  }

  bosToken_ = RequireToken("<s>");
  /* The prompt never holds a vocab id for an image row. This id fills those positions until the rows are copied. */
  placeholderToken_ = RequireToken("<|endoftext|>");
  RequireToken("<|user|>");
  RequireToken("<|assistant|>");

  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Phi3Vision: grid=%dx%d crops=%d image_rows=%d bos=%d placeholder=%d channels_last=%d prefill_limit=%d",
          spec_.gridRows, spec_.gridCols, crops_, imageRows_, bosToken_, placeholderToken_, channelsLast_ ? 1 : 0,
          DecoderMaxPrefillTokens());
}

/**
 * @brief Scale the image to fit the canvas and pad it with white.
 * The canvas is gridRows * 336 high and gridCols * 336 wide. The aspect ratio is kept and the image is centered.
 */
cv::Mat Phi3Vision::FitToCanvas(const cv::Mat& rgb) const {
  const int canvasW = spec_.gridCols * kCropSize;
  const int canvasH = spec_.gridRows * kCropSize;
  const double scale = std::min(static_cast<double>(canvasW) / rgb.cols, static_cast<double>(canvasH) / rgb.rows);
  const int newW = std::clamp(static_cast<int>(std::lround(rgb.cols * scale)), 1, canvasW);
  const int newH = std::clamp(static_cast<int>(std::lround(rgb.rows * scale)), 1, canvasH);
  cv::Mat resized;
  /* INTER_AREA averages the footprint when the image shrinks. A smaller image is enlarged bilinearly. */
  cv::resize(rgb, resized, cv::Size(newW, newH), 0.0, 0.0, scale < 1.0 ? cv::INTER_AREA : cv::INTER_LINEAR);
  cv::Mat canvas(canvasH, canvasW, CV_8UC3, cv::Scalar(255, 255, 255));
  resized.copyTo(canvas(cv::Rect((canvasW - newW) / 2, (canvasH - newH) / 2, newW, newH)));
  return canvas;
}

/**
 * @brief Write one 336x336 crop into the packed pixel_values buffer at crop slot @p index.
 * Expects a CV_32FC3 crop. Channel 0 is R.
 */
void Phi3Vision::PackCrop(const cv::Mat& crop, size_t index, std::vector<float>& packed) const {
  const size_t side = static_cast<size_t>(kCropSize);
  const size_t plane = side * side;
  float* base = packed.data() + index * plane * 3;
  for (size_t y = 0; y < side; ++y) {
    const cv::Vec3f* row = crop.ptr<cv::Vec3f>(static_cast<int>(y));
    for (size_t x = 0; x < side; ++x) {
      if (channelsLast_) {
        /* NHWC: interleave channels per pixel (R,G,B,R,G,B,...). */
        float* dst = base + (y * side + x) * 3;
        dst[0] = row[x][0];
        dst[1] = row[x][1];
        dst[2] = row[x][2];
      } else {
        /* NCHW (planar layout): all R values, then all G, then all B. */
        for (size_t c = 0; c < 3; ++c) base[c * plane + y * side + x] = row[x][static_cast<int>(c)];
      }
    }
  }
}

/**
 * @brief Pack the global crop, then the local crops in row-major grid order.
 * This is the order of the reference processor: the global image, then the grid cells top to bottom.
 */
std::vector<float> Phi3Vision::PackCrops(const cv::Mat& global, const cv::Mat& canvas) const {
  std::vector<float> packed(static_cast<size_t>(crops_) * kCropSize * kCropSize * 3);
  size_t index = 0;
  PackCrop(global, index++, packed);
  for (int r = 0; r < spec_.gridRows; ++r) {
    for (int c = 0; c < spec_.gridCols; ++c) {
      const cv::Mat tile = canvas(cv::Rect(c * kCropSize, r * kCropSize, kCropSize, kCropSize));
      PackCrop(tile, index++, packed);
    }
  }
  return packed;
}

/**
 * @brief Phi's PreprocessAndRunVision contract.
 * 1. Fit the RGB image to the crop-grid canvas, padded with white, and normalize it with the CLIP mean and std.
 * 2. Resize that canvas to one 336x336 global crop, and cut it into the grid of 336x336 local crops.
 * 3. Pack pixel_values as the global crop followed by the local crops, NCHW or NHWC as the graph expects.
 * 4. Run the vision graph.
 * 5. Return image-features.
 * Expects RGB. Mean and std were checked at load, so std is non-zero.
 * The reference processor picks a crop grid for each image. This one uses the fixed grid the graph was compiled for.
 * The fit-to-canvas resize uses OpenCV filters, so values can differ slightly from the reference's PIL resize.
 */
const vart::NpuTensor& Phi3Vision::PreprocessAndRunVision(const cv::Mat& rgb) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision vision: input %dx%d grid %dx%d", rgb.cols, rgb.rows,
          spec_.gridRows, spec_.gridCols);
  /* Step 1: fit to the canvas, then scale 8-bit pixels to float [0,1] and normalize each channel with
   * (pixel - mean) / std. */
  const cv::Mat canvas8 = FitToCanvas(rgb);
  cv::Mat canvas;
  canvas8.convertTo(canvas, CV_32FC3, 1.0 / 255.0);
  for (int y = 0; y < canvas.rows; ++y) {
    cv::Vec3f* row = canvas.ptr<cv::Vec3f>(y);
    for (int x = 0; x < canvas.cols; ++x) {
      for (int c = 0; c < 3; ++c) row[x][c] = (row[x][c] - spec_.mean[c]) / spec_.stdev[c];
    }
  }
  /* Step 2: the global crop is the whole canvas squeezed to one crop. The local crops are the grid cells. */
  cv::Mat global;
  cv::resize(canvas, global, cv::Size(kCropSize, kCropSize), 0.0, 0.0, cv::INTER_CUBIC);
  /* Step 3: reorder to the layout the vision graph expects and copy it into the pixel_values input tensor. */
  const std::vector<float> packed = PackCrops(global, canvas);
  vart::NpuTensor& pixels = vision_graph_.Input(pixelName_);
  WriteFloats(pixels, packed.data(), packed.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision vision: packed %zu floats into %s", packed.size(),
          pixelName_.c_str());
  /* Step 4: run CLIP, the HD feature transform, and the projector. The output holds imageRows_ rows of
   * hiddenSize_ floats that BuildPrefillInputs copies over the placeholder ids. */
  vision_graph_.Run();
  const vart::NpuTensor& features = vision_graph_.Output(featureName_);
  const size_t rows = features.get_info().size / static_cast<size_t>(hiddenSize_);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision vision: %s rows=%zu hidden=%d", featureName_.c_str(), rows,
          hiddenSize_);
  return features;
}

/**
 * @brief Build the Phi prefill step for one question.
 * A non-null features pointer holds imageRows_ rows of hiddenSize_ floats.
 * A null pointer is a text turn: the chat has no image rows and no feature rows are copied.
 * The ids are <s>, the chat before the image, one placeholder per image row, then the chat after the image.
 * Phi-3 has no image token in its vocab, so the two chat parts are tokenized apart, as the reference
 * processor tokenizes the text around <|image_1|>.
 * EmbedPrompt returns the decoder prefill inputs_embeds buffer. Image rows are written into it.
 */
LlmInput Phi3Vision::BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) {
  const bool hasImage = features != nullptr;
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Phi3Vision prefill: %s question_bytes=%zu grid=%dx%d image_rows=%d prefill_limit=%d",
          hasImage ? "image" : "text", question.size(), spec_.gridRows, spec_.gridCols, hasImage ? imageRows_ : 0,
          DecoderMaxPrefillTokens());
  /* Step 1: build the chat, cut at the image position when there is an image. */
  const PromptBuilder::Phi3Chat chat = PromptBuilder::Phi3(config_.tokenizer.systemPrompt, hasImage, question);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision prefill: before_bytes=%zu after_bytes=%zu",
          chat.beforeImage.size(), chat.afterImage.size());

  /* Step 2: tokenize each part. The prompt must fit the decoder's fixed prefill window because the
   * prefill tensors are statically sized. */
  std::vector<llm_tokenizer::TokenId> ids;
  ids.push_back(bosToken_);
  const std::vector<llm_tokenizer::TokenId> before = Tokenize(chat.beforeImage);
  ids.insert(ids.end(), before.begin(), before.end());
  /* Image rows go here. imageStart is the first image row's position in the prompt. */
  const size_t imageStart = ids.size();
  if (hasImage) {
    ids.insert(ids.end(), static_cast<size_t>(imageRows_), placeholderToken_);
    const std::vector<llm_tokenizer::TokenId> after = Tokenize(chat.afterImage);
    ids.insert(ids.end(), after.begin(), after.end());
  }
  if (static_cast<int>(ids.size()) > DecoderMaxPrefillTokens()) {
    throw std::runtime_error("prompt has " + std::to_string(ids.size()) +
                             " tokens; the decoder prefill takes at most " +
                             std::to_string(DecoderMaxPrefillTokens()));
  }
  const int totalTokens = static_cast<int>(ids.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision prefill: tokens image=%d text=%d total=%d",
          hasImage ? imageRows_ : 0, totalTokens - (hasImage ? imageRows_ : 0), totalTokens);

  /* Step 3: run every id (including the placeholders) through the embedder to fill the decoder's
   * inputs_embeds. Placeholder rows hold the <|endoftext|> embedding at this point. */
  const std::vector<int64_t> id64(ids.begin(), ids.end());
  vart::NpuTensor& embeds = EmbedPrompt(id64);

  /* Step 4: overwrite the placeholder rows with the vision-feature rows, in order. This is how the
   * image enters the decoder. */
  if (hasImage) {
    for (int i = 0; i < imageRows_; ++i) {
      CopyFloatRow(*features, i, embeds, static_cast<int>(imageStart) + i, hiddenSize_);
    }
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision prefill: copied %d vision rows into inputs_embeds at row %zu",
            imageRows_, imageStart);
  }

  /* Hand the decoder its inputs: the embeddings and the prompt length. */
  LlmInput prefill;
  prefill.embeds = embeds;
  prefill.tokenCount = totalTokens;
  return prefill;
}

/**
 * @brief Embed one sampled token.
 * This reuses the embedder output, which is safe because the prefill rows already sit in the decoder input.
 */
LlmInput Phi3Vision::BuildDecodeInputs(int32_t token) {
  /* Embed the single sampled token id (a 1-element int64 input to the embedder). */
  const int64_t id = token;
  vart::NpuTensor& idTensor = embedder_graph_.Input(idsName_);
  WriteInts(idTensor, &id, 1);
  vart::NpuTensor& stepEmbeds = Embed({{"input-ids", &idTensor}});
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Phi3Vision decode: token=%d", token);
  LlmInput decode;
  decode.embeds = stepEmbeds;
  decode.tokenCount = 1;
  return decode;
}
