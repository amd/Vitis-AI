/**
 * @file object_detection.cpp
 *
 * @copyright Copyright 2026 Advanced Micro Devices Inc.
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
 */

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>

#include <opencv2/opencv.hpp>

#include "common.h"
#include "object_detection.h"
#include "utils/log.h"

namespace
{
struct Detection
{
	float x1, y1, x2, y2;
	float score;
	int   cls;
};

struct CocoDump
{
	std::ofstream  file;
	std::set<long> image_ids;
	size_t         nbDetections = 0;
};

// How a detection output lays out its anchors: each has a center-xywh box, an objectness for
// YOLOv5/YOLOX heads, then nc class scores, nch channels in all.
struct DetectionLayout
{
	size_t nch;
	size_t na;
	bool   chan_major; // [N, nch, anchors] rather than [N, anchors, nch]
	bool   objectness;

	size_t first_class() const { return objectness ? 5 : 4; }
	size_t nc() const { return nch - first_class(); }
};
} // namespace

// Ultralytics val defaults, the settings published COCO mAPs are measured with.
#define YOLO_IOU_THRESHOLD 0.7f
#define YOLO_MAX_NMS       30000
#define YOLO_MAX_DET       300

// COCO category ids of the 80 detection classes, in class index order.
static const int COCO80_TO_91[80] = { 1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 13, 14, 15, 16, 17,
	                                  18, 19, 20, 21, 22, 23, 24, 25, 27, 28, 31, 32, 33, 34, 35, 36,
	                                  37, 38, 39, 40, 41, 42, 43, 44, 46, 47, 48, 49, 50, 51, 52, 53,
	                                  54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 67, 70, 72, 73,
	                                  74, 75, 76, 77, 78, 79, 80, 81, 82, 84, 85, 86, 87, 88, 89, 90 };

static float iou(const Detection& a, const Detection& b)
{
	float iw    = std::max(0.0f, std::min(a.x2, b.x2) - std::max(a.x1, b.x1));
	float ih    = std::max(0.0f, std::min(a.y2, b.y2) - std::max(a.y1, b.y1));
	float inter = iw * ih;
	float uni   = (a.x2 - a.x1) * (a.y2 - a.y1) + (b.x2 - b.x1) * (b.y2 - b.y1) - inter;
	return uni > 0 ? inter / uni : 0;
}

/* Candidates then per-class greedy NMS, in network input pixels. Without objectness (YOLOv8), every
 * class above the threshold is a candidate. With objectness (YOLOv5/YOLOX), an anchor is only a
 * candidate for its best class, scored objectness * class score, as the YOLOX demo and the NMS
 * postprocess transform score it: the output of that transform then goes through unchanged. */
static int decode_yolo(const float*            out,
                       const DetectionLayout&  layout,
                       float                   conf_threshold,
                       std::vector<Detection>& kept)
{
	const size_t nch = layout.nch, na = layout.na, first = layout.first_class();
	auto at = [&](size_t c, size_t a) { return layout.chan_major ? out[c * na + a] : out[a * nch + c]; };

	std::vector<Detection> cand;
	for (size_t a = 0; a < na; a++)
	{
		float cx = at(0, a), cy = at(1, a), w = at(2, a), h = at(3, a);
		float x1 = cx - w / 2, y1 = cy - h / 2, x2 = cx + w / 2, y2 = cy + h / 2;
		if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(w) || !std::isfinite(h)
		    || !std::isfinite(x1) || !std::isfinite(y1) || !std::isfinite(x2) || !std::isfinite(y2))
			return vart_ml_log_err_msg(
			    vart_ml_error::CONFIG_BAD_ARGUMENT, "--postprocess: nonfinite box at anchor %zu.\n", a);

		const float obj = layout.objectness ? at(4, a) : 1.0f;
		if (!std::isfinite(obj))
			return vart_ml_log_err_msg(vart_ml_error::CONFIG_BAD_ARGUMENT,
			                           "--postprocess: nonfinite objectness at anchor %zu.\n",
			                           a);

		float best     = -INFINITY;
		int   best_cls = -1;
		for (size_t c = first; c < nch; c++)
		{
			float s = at(c, a);
			if (!std::isfinite(s))
				return vart_ml_log_err_msg(vart_ml_error::CONFIG_BAD_ARGUMENT,
				                           "--postprocess: nonfinite score at anchor %zu, class %zu.\n",
				                           a,
				                           c - first);
			if (!layout.objectness)
			{
				if (s > conf_threshold)
					cand.push_back({ x1, y1, x2, y2, s, static_cast<int>(c - first) });
			}
			else if (s > best)
			{
				best     = s;
				best_cls = static_cast<int>(c - first);
			}
		}
		if (layout.objectness && obj * best > conf_threshold)
			cand.push_back({ x1, y1, x2, y2, obj * best, best_cls });
	}

	auto by_score = [](const Detection& l, const Detection& r) { return l.score > r.score; };
	if (cand.size() > YOLO_MAX_NMS)
	{
		std::partial_sort(cand.begin(), cand.begin() + YOLO_MAX_NMS, cand.end(), by_score);
		cand.resize(YOLO_MAX_NMS);
	}
	else
		std::sort(cand.begin(), cand.end(), by_score);

	kept.clear();
	for (const auto& d : cand)
	{
		bool suppressed = false;
		for (const auto& k : kept)
			if (k.cls == d.cls && iou(k, d) > YOLO_IOU_THRESHOLD)
			{
				suppressed = true;
				break;
			}
		if (!suppressed)
		{
			kept.push_back(d);
			if (kept.size() == YOLO_MAX_DET)
				break;
		}
	}

	return vart_ml_error::SUCCESS;
}

static int coco_dump_open(CocoDump& dump, const std::string& path)
{
	dump.file.open(path);
	if (!dump.file)
		return vart_ml_log_err_msg(
		    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Cannot open %s for writing.\n", path.c_str());

	dump.file << "[";
	return vart_ml_error::SUCCESS;
}

/* The layout of the detection output: the channels are 4 + nc without objectness (YOLOv8), or
 * 5 + nc with it (YOLOv5/YOLOX), on exactly one of the last two dimensions. A shape both layouts
 * could read is rejected rather than guessed. */
static int detection_layout(const struct options&                   options,
                            const std::vector<vart::NpuTensorInfo>& output_infos,
                            DetectionLayout&                        layout)
{
	if (output_infos.size() != 1 || output_infos[0].shape.size() < 2)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "--postprocess expects a single [N, 4 + nc, anchors] detection output, "
		                           "got %zu outputs. Is --useOnnxSubgraphs set?\n",
		                           output_infos.size());

	const auto&  shape = output_infos[0].shape;
	const size_t d0    = shape[shape.size() - 2];
	const size_t d1    = shape[shape.size() - 1];
	const size_t nc    = options.classes.empty() ? 80 : options.classes.size();

	size_t nb_layouts = 0;
	for (bool objectness : { false, true })
	{
		const size_t nch = 4 + objectness + nc;
		if ((d0 == nch) == (d1 == nch))
			continue;
		layout.nch        = nch;
		layout.chan_major = d0 == nch;
		layout.na         = layout.chan_major ? d1 : d0;
		layout.objectness = objectness;
		nb_layouts++;
	}
	if (nb_layouts != 1)
		return vart_ml_log_err_msg(
		    vart_ml_error::TOOLS_BAD_USAGE,
		    "--postprocess: output %s must have exactly one dimension equal to either %zu (4 + nc, YOLOv8) "
		    "or %zu (5 + nc, YOLOv5/YOLOX objectness). Use --classes for a model with a subset of COCO "
		    "classes.\n",
		    output_infos[0].name.c_str(),
		    4 + nc,
		    5 + nc);

	const size_t nch = layout.nch, na = layout.na;
	if (na == 0 || output_infos[0].size / nch != na || output_infos[0].size % nch != 0)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "--postprocess: output %s is not a [N, %zu, anchors] detection tensor.\n",
		                           output_infos[0].name.c_str(),
		                           nch);
	return vart_ml_error::SUCCESS;
}

int validate_yolo_output(const struct options& options, const std::vector<vart::NpuTensorInfo>& output_infos)
{
	DetectionLayout layout;
	int             err = detection_layout(options, output_infos, layout);
	if (err)
		return err;

	const vart::DataType dtype = output_infos[0].data_type;
	if (dtype != vart::DataType::FLOAT32 && dtype != vart::DataType::INT8 && dtype != vart::DataType::UINT8)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_INVALID_QUANTIZATION_TYPE,
		                           "--postprocess: unsupported data type for output %s.\n",
		                           output_infos[0].name.c_str());
	return vart_ml_error::SUCCESS;
}

static int yolo_postprocess_batch(PostprocessStats&                                stats,
                                  const struct options&                            options,
                                  std::shared_ptr<vart::Runner>                    runner,
                                  const std::vector<vart::NpuTensorInfo>&          output_infos,
                                  const std::vector<std::vector<vart::NpuTensor>>& output_tensors,
                                  size_t                                           first_image_index,
                                  std::vector<std::vector<Detection>>&             detections)
{
	int err = validate_yolo_output(options, output_infos);
	if (err)
		return err;

	DetectionLayout layout;
	err = detection_layout(options, output_infos, layout);
	if (err)
		return err;

	const size_t         nch   = layout.nch;
	const size_t         na    = layout.na;
	const vart::DataType dtype = output_infos[0].data_type;
	const float          scale =
        dtype == vart::DataType::FLOAT32 ? 1.0f : runner->get_quant_parameters(output_infos[0].name).scale;

	if (!std::isfinite(scale) || scale <= 0.0f)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_INVALID_QUANTIZATION_TYPE,
		                           "--postprocess: output %s has invalid quantization scale %g.\n",
		                           output_infos[0].name.c_str(),
		                           scale);

	const size_t nb = std::min(output_tensors.size(), options.nbImages - first_image_index);
	detections.assign(nb, {});

	std::vector<float> dequant;
	for (size_t b = 0; b < nb; b++)
	{
		const auto   t0  = std::chrono::steady_clock::now();
		const void*  buf = output_tensors[b][0].get_virtual_address();
		const float* out;

		if (dtype == vart::DataType::FLOAT32)
			out = static_cast<const float*>(buf);
		else
		{
			dequant.resize(nch * na);
			for (size_t j = 0; j < dequant.size(); j++)
				dequant[j] = (dtype == vart::DataType::INT8 ? static_cast<const int8_t*>(buf)[j]
				                                            : static_cast<const uint8_t*>(buf)[j])
				             / scale;
			out = dequant.data();
		}

		err = decode_yolo(out, layout, options.confThreshold, detections[b]);
		if (err)
			return err;

		stats.times_ms.push_back(
		    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
		stats.nbDetections += detections[b].size();
		stats.nc         = layout.nc();
		stats.objectness = layout.objectness;
	}

	return vart_ml_error::SUCCESS;
}

void print_postprocess_summary(const struct options& options, const PostprocessStats& stats)
{
	if (stats.times_ms.empty())
		return;

	std::vector<double> t = stats.times_ms;
	std::sort(t.begin(), t.end());
	double mean = 0;
	for (double x : t)
		mean += x;
	mean /= t.size();

	const size_t mid    = t.size() / 2;
	const double median = t.size() % 2 ? t[mid] : (t[mid - 1] + t[mid]) / 2.0;

	std::cout << "[AMD] Postprocess (" << (stats.objectness ? "YOLOv5/YOLOX" : "YOLOv8")
	          << " decode + NMS, conf > " << options.confThreshold << "): " << std::fixed
	          << std::setprecision(2) << "median " << median << " ms/img (min " << t.front() << ", max "
	          << t.back() << ", mean " << mean << ") on " << t.size() << " images, "
	          << static_cast<double>(stats.nbDetections) / t.size() << " detections/img" << std::endl;
}

static int coco_dump_batch(CocoDump&                                  dump,
                           const struct options&                      options,
                           const vart::NpuTensorInfo&                 input_info,
                           size_t                                     nc,
                           const std::vector<std::vector<Detection>>& detections,
                           size_t                                     first_image_index)
{
	if (!options.classes.empty() && options.classes.size() != nc)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "--classes lists %zu classes but the model has %zu.\n",
		                           options.classes.size(),
		                           nc);

	if (options.classes.empty() && nc != 80)
		return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
		                           "COCO export requires 80 classes or an explicit --classes mapping.\n");

	size_t net_h, net_w;
	if (options.in_isNative)
	{
		auto hwc = native_hwc_shape(input_info);
		net_h    = hwc[0];
		net_w    = hwc[1];
	}
	else
	{
		net_h = input_info.shape[1];
		net_w = input_info.shape[2];
	}

	for (size_t b = 0; b < detections.size(); b++)
	{
		const std::string& path = options.images_paths[first_image_index + b];
		const std::string  stem = std::filesystem::path(path).stem().string();

		long image_id;
		auto [end, ec] = std::from_chars(stem.data(), stem.data() + stem.size(), image_id);
		if (ec != std::errc() || end != stem.data() + stem.size())
			return vart_ml_log_err_msg(vart_ml_error::TOOLS_BAD_USAGE,
			                           "--dumpCocoJson: cannot get a COCO image id from file name %s.\n",
			                           path.c_str());

		if (!dump.image_ids.insert(image_id).second)
			continue;

		cv::Mat image = cv::imread(path);
		if (image.empty())
			return vart_ml_log_err_msg(
			    vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Cannot read image %s.\n", path.c_str());

		auto        g  = resizeGeometry(options, image.rows, image.cols, net_h, net_w);
		const float sx = static_cast<float>(g.resized_w) / image.cols;
		const float sy = static_cast<float>(g.resized_h) / image.rows;

		for (const auto& d : detections[b])
		{
			float x1 = std::clamp((d.x1 - g.offset_x) / sx, 0.0f, static_cast<float>(image.cols));
			float y1 = std::clamp((d.y1 - g.offset_y) / sy, 0.0f, static_cast<float>(image.rows));
			float x2 = std::clamp((d.x2 - g.offset_x) / sx, 0.0f, static_cast<float>(image.cols));
			float y2 = std::clamp((d.y2 - g.offset_y) / sy, 0.0f, static_cast<float>(image.rows));
			int   category =
                !options.classes.empty() ? COCO80_TO_91[options.classes[d.cls]] : COCO80_TO_91[d.cls];

			dump.file << (dump.nbDetections++ ? ",\n" : "\n") << std::fixed << std::setprecision(3)
			          << "{\"image_id\": " << image_id << ", \"category_id\": " << category << ", \"bbox\": ["
			          << x1 << ", " << y1 << ", " << x2 - x1 << ", " << y2 - y1
			          << "], \"score\": " << std::setprecision(5) << d.score << "}";
		}
	}

	if (!dump.file)
		return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Error writing COCO results.\n");

	return vart_ml_error::SUCCESS;
}

static int coco_dump_close(CocoDump& dump)
{
	dump.file << "\n]\n";
	dump.file.close();
	if (dump.file.fail())
		return vart_ml_log_err_msg(vart_ml_error::FILE_ACCESS_OPEN_FAILURE, "Error writing COCO results.\n");

	std::cout << "[AMD] Wrote " << dump.nbDetections << " detections for " << dump.image_ids.size()
	          << " images in COCO results format." << std::endl;
	return vart_ml_error::SUCCESS;
}

int postprocess_yolo_outputs(PostprocessStats&                                             stats,
                             const struct options&                                         options,
                             std::shared_ptr<vart::Runner>                                 runner,
                             const vart::NpuTensorInfo&                                    input_info,
                             const std::vector<vart::NpuTensorInfo>&                       output_infos,
                             const std::vector<std::vector<std::vector<vart::NpuTensor>>>& output_tensors)
{
	const bool dump_coco = !options.dumpCocoJson.empty();
	CocoDump   dump;
	if (dump_coco)
	{
		int err = coco_dump_open(dump, options.dumpCocoJson);
		if (err)
			return err;
	}

	std::vector<std::vector<Detection>> detections;
	for (size_t batch = 0; batch < output_tensors.size(); batch++)
	{
		int err = yolo_postprocess_batch(stats,
		                                 options,
		                                 runner,
		                                 output_infos,
		                                 output_tensors[batch],
		                                 batch * options.batchSize,
		                                 detections);
		if (err)
			return err;
		if (dump_coco)
		{
			err = coco_dump_batch(dump, options, input_info, stats.nc, detections, batch * options.batchSize);
			if (err)
				return err;
		}
	}

	return dump_coco ? coco_dump_close(dump) : vart_ml_error::SUCCESS;
}
