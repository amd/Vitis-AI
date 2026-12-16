/*
 * Copyright (C) 2025-2026 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software
 * is furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
 * KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO
 * EVENT SHALL "AMD" BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
 * OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE. Except as contained in this notice, the name of the AMD shall
 * not be used in advertising or otherwise to promote the sale, use or other
 * dealings in this Software without prior written authorization from AMD.
 */

#pragma once
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

/* ============================ Performance reporting ============================
 * Shared helpers for formatting numbers and rendering the "Performance" summary
 * tables printed by the example applications. Consolidated here so the table
 * layout and number formatting stay consistent across apps.
 */

/** A single metric/value pair for the two-column performance table. */
struct PerfRow {
  std::string metric;  ///< Metric name shown in the left column.
  std::string value;   ///< Formatted metric value shown in the right column.
};

/** One benchmark entry for the labelled three-column performance table. */
struct PerfEntry {
  std::string label;           ///< Row label (e.g. pass or model name).
  std::string inference_time;  ///< Formatted average inference time.
  std::string throughput;      ///< Formatted average throughput.
};

/** Formats @p v with two decimal places and no unit (e.g. "12.34"). */
inline std::string fmt2(double v) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << v;
  return oss.str();
}

/**
 * @brief Formats @p ms as a per-inference latency string (e.g. "12.34 ms/inference").
 *
 * Use this overload when the value being reported does not correspond to a single,
 * well-defined Data Parallelism size (dp_size) - i.e. the number of HW instances the
 * compiled model is replicated across and executed on in parallel (e.g. it aggregates
 * concurrently-running models with different dp_size, or the underlying runtime may
 * internally split one call into more than one dp_size-wide parallel execution) -
 * annotating it with a dp_size would misrepresent what was actually measured.
 */
inline std::string fmt_ms_per_inference(double ms) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << ms << " ms/inference";
  return oss.str();
}

/**
 * @brief Formats @p ms as a per-inference latency string annotated with the Data
 * Parallelism size (dp_size) that one inference call processes (e.g.
 * "12.34 ms/inference (dp_size=4)").
 *
 * dp_size is the number of HW instances the compiled model is replicated across; one
 * inference call runs the model in parallel on all dp_size instances simultaneously.
 * Use this overload only when one measured inference call is known to correspond to
 * exactly @p batch_size frames executed this way (e.g. one vart::Runner::execute()
 * call, whose batch size always equals the compiled model's dp_size) - not when a
 * runtime may internally loop over multiple dp_size-wide executions per call.
 */
inline std::string fmt_ms_per_inference(double ms, size_t batch_size) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << ms << " ms/inference (dp_size=" << batch_size << ")";
  return oss.str();
}

/** Formats @p fps as a throughput string (e.g. "12.34 FPS"). */
inline std::string fmt_fps(double fps) {
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(2) << fps << " FPS";
  return oss.str();
}

/**
 * @brief Renders a two-column ("Metric" | "Value") performance table.
 *
 * Column widths auto-size to the widest header/cell, a centered "Performance"
 * title spans both columns, and a dashed separator is drawn between rows.
 *
 * Example output:
 * @verbatim
 * +------------------------+--------------------------------+
 * |                       Performance                       |
 * +------------------------+--------------------------------+
 * | Metric                 | Value                          |
 * +------------------------+--------------------------------+
 * | Average Inference Time | x.xx ms/inference (dp_size=N)  |
 * |------------------------|--------------------------------|
 * | Average Throughput     | xxx.xx FPS                     |
 * +------------------------+--------------------------------+
 * @endverbatim
 *
 * @param rows Metric/value pairs to display, one per table row.
 */
inline void print_perf_table(const std::vector<PerfRow>& rows) {
  /* h_* = column header text; w_* = column display widths (grown to the widest
   * header/cell so the columns line up); r = one metric/value row from rows. */
  const std::string h_metric = "Metric";
  const std::string h_value = "Value";
  size_t w_metric = h_metric.size();
  size_t w_value = h_value.size();
  for (const auto& r : rows) {
    if (r.metric.size() > w_metric) w_metric = r.metric.size();
    if (r.value.size() > w_value) w_value = r.value.size();
  }
  const std::string sep_plus = "+-" + std::string(w_metric, '-') + "-+-" + std::string(w_value, '-') + "-+";
  const std::string sep_pipe = "|-" + std::string(w_metric, '-') + "-|-" + std::string(w_value, '-') + "-|";
  const std::string title = "Performance";
  const size_t title_width = w_metric + w_value + 3;
  const size_t left_pad = (title_width > title.size()) ? (title_width - title.size()) / 2 : 0;
  const size_t right_pad = (title_width > title.size()) ? (title_width - title.size() - left_pad) : 0;
  std::cout << sep_plus << "\n";
  std::cout << "| " << std::string(left_pad, ' ') << title << std::string(right_pad, ' ') << " |\n";
  std::cout << sep_plus << "\n";
  std::cout << "| " << std::left << std::setw(w_metric) << h_metric << " | " << std::setw(w_value) << h_value
            << " |\n";
  std::cout << sep_plus << "\n";
  for (size_t i = 0; i < rows.size(); ++i) {
    std::cout << "| " << std::left << std::setw(w_metric) << rows[i].metric << " | " << std::setw(w_value)
              << rows[i].value << " |\n";
    if (i + 1 < rows.size()) {
      std::cout << sep_pipe << "\n";
    }
  }
  std::cout << sep_plus << std::endl;
}

/**
 * @brief Renders an N-column performance table with a centered "Performance" title.
 *
 * Column widths auto-size to the widest header/cell.
 *
 * Example output (group_separators = true; a divider precedes each new group,
 * i.e. each row whose first cell is non-empty). With group_separators = false the
 * inter-group divider between the two model groups is omitted:
 * @verbatim
 * +---------+------------+---------------------------------+------------------+
 * |                             Performance                                    |
 * +---------+------------+---------------------------------+------------------+
 * | Models  | Category   | Time                             | Throughput (FPS) |
 * +---------+------------+---------------------------------+------------------+
 * | Model x | PreProcess | x.xx ms/frame                    | -                |
 * |         | Inference  | x.xx ms/inference (dp_size=N)    | -                |
 * |         | Pipeline   | x.xx ms/frame                    | xxx.xx           |
 * +---------+------------+---------------------------------+------------------+
 * | Model x | PreProcess | x.xx ms/frame                    | -                |
 * |         | Inference  | x.xx ms/inference (dp_size=N)    | -                |
 * |         | Pipeline   | x.xx ms/frame                    | xxx.xx           |
 * +---------+------------+---------------------------------+------------------+
 * @endverbatim
 *
 * @note Inference time is per execute call; Pipeline time is per frame (per-frame apps: FPS = 1000 / pipeline_ms).
 *
 * @param headers           Column headers; their count defines the column count.
 * @param rows              Table rows; cells beyond the header count are ignored and
 *                          missing trailing cells render as empty.
 * @param group_separators  When true, a divider is drawn before each new group (a row
 *                          whose first cell is non-empty, except the first row); when
 *                          false, no inter-row dividers are drawn.
 */
inline void print_perf_table(const std::vector<std::string>& headers,
                             const std::vector<std::vector<std::string>>& rows,
                             bool group_separators = true) {
  const size_t ncols = headers.size();
  /* w[c] = display width of column c (grown to the widest header/cell in that column);
   * c = column index; r = one table row (a vector of cell strings). */
  std::vector<size_t> w(ncols, 0);
  for (size_t c = 0; c < ncols; ++c) {
    w[c] = headers[c].size();
  }
  for (const auto& r : rows) {
    for (size_t c = 0; c < ncols && c < r.size(); ++c) {
      if (r[c].size() > w[c]) w[c] = r[c].size();
    }
  }

  std::string sep = "+";
  for (size_t c = 0; c < ncols; ++c) {
    sep += "-" + std::string(w[c], '-') + "-+";
  }

  size_t inner = (ncols > 0) ? (ncols - 1) * 3 : 0;  // " | " between columns
  for (size_t c = 0; c < ncols; ++c) {
    inner += w[c];
  }
  const std::string title = "Performance";
  const size_t left_pad = (inner > title.size()) ? (inner - title.size()) / 2 : 0;
  const size_t right_pad = (inner > title.size()) ? (inner - title.size() - left_pad) : 0;

  auto print_row = [&](const std::vector<std::string>& cells) {
    std::cout << "|";
    for (size_t c = 0; c < ncols; ++c) {
      std::cout << " " << std::left << std::setw(w[c]) << (c < cells.size() ? cells[c] : std::string()) << " |";
    }
    std::cout << "\n";
  };

  std::cout << sep << "\n";
  std::cout << "| " << std::string(left_pad, ' ') << title << std::string(right_pad, ' ') << " |\n";
  std::cout << sep << "\n";
  print_row(headers);
  std::cout << sep << "\n";
  for (size_t r = 0; r < rows.size(); ++r) {
    /* Draw a divider before each new group (a row whose first cell is non-empty), except the first. */
    if (group_separators && r > 0 && !rows[r].empty() && !rows[r][0].empty()) {
      std::cout << sep << "\n";
    }
    print_row(rows[r]);
  }
  std::cout << sep << std::endl;
}

/**
 * @brief Renders a labelled three-column benchmark performance table.
 *
 * Columns are @p label_col, "Average Inference Time" and "Average Throughput",
 * under a centered "Performance" title.
 *
 * Example output (label_col = "Model"):
 * @verbatim
 * +---------+---------------------------------+--------------------+
 * |                       Performance                              |
 * +---------+---------------------------------+--------------------+
 * | Model   | Average Inference Time          | Average Throughput |
 * +---------+---------------------------------+--------------------+
 * | Model_x | x.xx ms/inference (dp_size=N)   | xxx.xx FPS         |
 * | Model_x | x.xx ms/inference (dp_size=N)   | xxx.xx FPS         |
 * +---------+---------------------------------+--------------------+
 * @endverbatim
 *
 * @param label_col Header for the first (label) column.
 * @param entries   Benchmark entries, one per table row.
 */
inline void print_perf_table(const std::string& label_col, const std::vector<PerfEntry>& entries) {
  /* h_* = column header text; w_* = column display widths (grown to the widest
   * header/cell so the columns line up); e = one benchmark entry from entries. */
  const std::string h_inf = "Average Inference Time";
  const std::string h_fps = "Average Throughput";
  size_t w_label = label_col.size();
  size_t w_inf = h_inf.size();
  size_t w_fps = h_fps.size();
  for (const auto& e : entries) {
    if (e.label.size() > w_label) w_label = e.label.size();
    if (e.inference_time.size() > w_inf) w_inf = e.inference_time.size();
    if (e.throughput.size() > w_fps) w_fps = e.throughput.size();
  }
  const std::string sep = "+-" + std::string(w_label, '-') + "-+-" + std::string(w_inf, '-') + "-+-" +
                          std::string(w_fps, '-') + "-+";
  const std::string title = "Performance";
  const size_t title_width = w_label + w_inf + w_fps + 6;
  const size_t left_pad = (title_width > title.size()) ? (title_width - title.size()) / 2 : 0;
  const size_t right_pad = (title_width > title.size()) ? (title_width - title.size() - left_pad) : 0;
  std::cout << sep << "\n";
  std::cout << "| " << std::string(left_pad, ' ') << title << std::string(right_pad, ' ') << " |\n";
  std::cout << sep << "\n";
  std::cout << "| " << std::left << std::setw(w_label) << label_col << " | " << std::setw(w_inf) << h_inf << " | "
            << std::setw(w_fps) << h_fps << " |\n";
  std::cout << sep << "\n";
  for (const auto& e : entries) {
    std::cout << "| " << std::left << std::setw(w_label) << e.label << " | " << std::setw(w_inf) << e.inference_time
              << " | " << std::setw(w_fps) << e.throughput << " |\n";
  }
  std::cout << sep << std::endl;
}

/**
 * @brief Loads raw float data from a binary file into a vector.
 *
 * This function reads a binary file containing raw float values and loads the
 * data into the provided vector. The shape of the data can also be set or
 * inferred as needed.
 *
 * @param filename The path to the binary file containing raw float data.
 * @param data Reference to a vector where the loaded float data will be stored.
 * @param shape Reference to a vector representing the shape of the data. This
 * may be set or updated by the function.
 * @return true if the data was loaded successfully, false otherwise.
 */
inline bool load_raw_float(const std::string& filename, std::vector<float>& data, std::vector<int64_t>& shape) {
  std::ifstream f(filename, std::ios::binary);
  if (!f)
    return false;

  /* Check for empty shape */
  if (shape.empty()) {
    std::cerr << "Error: Empty shape provided for input file: " << filename << std::endl;
    return false;
  }

  /* First, determine the file size to understand available data */
  f.seekg(0, std::ios::end);
  std::streampos file_pos = f.tellg();

  /* Check for tellg() error */
  if (file_pos == static_cast<std::streampos>(-1)) {
    std::cerr << "Error: Failed to determine file size for: " << filename << std::endl;
    return false;
  }

  size_t file_size_bytes = static_cast<size_t>(file_pos);

  /* Check for empty file */
  if (file_size_bytes == 0) {
    std::cerr << "Warning: Input file is empty: " << filename << std::endl;
    return false;
  }

  /* Check for alignment with element size */
  if (file_size_bytes % sizeof(float) != 0) {
    std::cerr << "Warning: File size (" << file_size_bytes << " bytes) is not a multiple of element size ("
              << sizeof(float) << " bytes) for file: " << filename << std::endl;
  }

  size_t file_size_floats = file_size_bytes / sizeof(float);
  f.seekg(0, std::ios::beg);

  /* Calculate single element size (excluding batch dimension) and handle dynamic dimensions */
  size_t single_element_size = 1;
  constexpr size_t SIZE_MAX_SAFE = SIZE_MAX / 2; /* Conservative overflow threshold */

  for (size_t i = 1; i < shape.size(); ++i) {
    if (shape[i] <= 0) {
      shape[i] = 1; /* Set dynamic dimensions to 1 */
    }

    /* Check for potential overflow before multiplication */
    if (single_element_size > 0 && static_cast<size_t>(shape[i]) > SIZE_MAX_SAFE / single_element_size) {
      std::cerr << "Error: Tensor size overflow detected for file: " << filename << std::endl;
      return false;
    }

    single_element_size *= static_cast<size_t>(shape[i]);
  }

  /* Handle batch dimension (dimension 0) separately */
  if (shape[0] <= 0) {
    shape[0] = 1;
  }

  /* Determine how many complete elements are in the file */
  size_t elements_in_file = (single_element_size > 0) ? file_size_floats / single_element_size : 0;

  /* Load all available data from file, regardless of model batch size
   * The application will handle batching during inference */
  size_t data_to_load = file_size_floats;

  /* Update batch dimension to reflect actual elements in file if originally > 1 */
  if (elements_in_file > 0 && single_element_size > 0) {
    size_t calculated_batch = file_size_floats / single_element_size;
    if (calculated_batch > 0) {
      shape[0] = static_cast<int64_t>(calculated_batch);
    }
  }

  data.resize(data_to_load);
  f.read(reinterpret_cast<char*>(data.data()), data_to_load * sizeof(float));

  /* Verify read was successful */
  if (!f) {
    std::cerr << "Error: Failed to read data from file: " << filename << std::endl;
    return false;
  }

  return true;
}

/**
 * @brief Saves raw float data to a binary file.
 *
 * This function writes the contents of a float vector to a binary file in raw
 * format.
 *
 * @param filename The path to the binary file where the float data will be
 * saved.
 * @param data The vector containing float data to be written to the file.
 * @return true if the data was saved successfully, false otherwise.
 */
inline bool save_raw_float(const std::string& filename, const std::vector<float>& data) {
  /* Check for empty data */
  if (data.empty()) {
    std::cerr << "Warning: Attempting to save empty data to: " << filename << std::endl;
    return false;
  }

  std::ofstream f(filename, std::ios::binary);
  if (!f)
    return false;
  f.write(reinterpret_cast<const char*>(data.data()), data.size() * sizeof(float));

  /* Verify write was successful */
  if (!f) {
    std::cerr << "Error: Failed to write data to file: " << filename << std::endl;
    return false;
  }

  return true;
}

/**
 * @brief Loads raw int8 data from a binary file into a vector.
 *
 * This function reads a binary file containing raw int8 values and loads the
 * data into the provided vector. Supports batch loading.
 *
 * @param filename The path to the binary file containing raw int8 data.
 * @param data Reference to a vector where the loaded int8 data will be stored.
 * @param shape Reference to a vector representing the shape of the data.
 * @return true if the data was loaded successfully, false otherwise.
 */
inline bool load_raw_int8(const std::string& filename, std::vector<int8_t>& data, std::vector<int64_t>& shape) {
  std::ifstream f(filename, std::ios::binary);
  if (!f)
    return false;

  /* Check for empty shape */
  if (shape.empty()) {
    std::cerr << "Error: Empty shape provided for input file: " << filename << std::endl;
    return false;
  }

  /* First, determine the file size to understand available data */
  f.seekg(0, std::ios::end);
  std::streampos file_pos = f.tellg();

  /* Check for tellg() error */
  if (file_pos == static_cast<std::streampos>(-1)) {
    std::cerr << "Error: Failed to determine file size for: " << filename << std::endl;
    return false;
  }

  size_t file_size_bytes = static_cast<size_t>(file_pos);

  /* Check for empty file */
  if (file_size_bytes == 0) {
    std::cerr << "Warning: Input file is empty: " << filename << std::endl;
    return false;
  }

  /* Check for alignment with element size (always 1 for int8, but kept for consistency) */
  if (file_size_bytes % sizeof(int8_t) != 0) {
    std::cerr << "Warning: File size (" << file_size_bytes << " bytes) is not a multiple of element size ("
              << sizeof(int8_t) << " bytes) for file: " << filename << std::endl;
  }

  size_t file_size_elements = file_size_bytes / sizeof(int8_t);
  f.seekg(0, std::ios::beg);

  /* Calculate single element size (excluding batch dimension) and handle dynamic dimensions */
  size_t single_element_size = 1;
  constexpr size_t SIZE_MAX_SAFE = SIZE_MAX / 2; /* Conservative overflow threshold */

  for (size_t i = 1; i < shape.size(); ++i) {
    if (shape[i] <= 0) {
      shape[i] = 1; /* Set dynamic dimensions to 1 */
    }

    /* Check for potential overflow before multiplication */
    if (single_element_size > 0 && static_cast<size_t>(shape[i]) > SIZE_MAX_SAFE / single_element_size) {
      std::cerr << "Error: Tensor size overflow detected for file: " << filename << std::endl;
      return false;
    }

    single_element_size *= static_cast<size_t>(shape[i]);
  }

  /* Handle batch dimension (dimension 0) separately */
  if (shape[0] <= 0) {
    shape[0] = 1;
  }

  /* Determine how many complete elements are in the file */
  size_t elements_in_file = (single_element_size > 0) ? file_size_elements / single_element_size : 0;

  /* Load all available data from file, regardless of model batch size */
  size_t data_to_load = file_size_elements;

  /* Update batch dimension to reflect actual elements in file if originally > 1 */
  if (elements_in_file > 0 && single_element_size > 0) {
    size_t calculated_batch = file_size_elements / single_element_size;
    if (calculated_batch > 0) {
      shape[0] = static_cast<int64_t>(calculated_batch);
    }
  }

  data.resize(data_to_load);
  f.read(reinterpret_cast<char*>(data.data()), data_to_load * sizeof(int8_t));

  /* Verify read was successful */
  if (!f) {
    std::cerr << "Error: Failed to read data from file: " << filename << std::endl;
    return false;
  }

  return true;
}

/**
 * @brief Saves raw int8 data to a binary file.
 *
 * This function writes the contents of an int8 vector to a binary file in raw
 * format.
 *
 * @param filename The path to the binary file where the int8 data will be
 * saved.
 * @param data The vector containing int8 data to be written to the file.
 * @return true if the data was saved successfully, false otherwise.
 */
inline bool save_raw_int8(const std::string& filename, const std::vector<int8_t>& data) {
  /* Check for empty data */
  if (data.empty()) {
    std::cerr << "Warning: Attempting to save empty data to: " << filename << std::endl;
    return false;
  }

  std::ofstream f(filename, std::ios::binary);
  if (!f)
    return false;
  f.write(reinterpret_cast<const char*>(data.data()), data.size() * sizeof(int8_t));

  /* Verify write was successful */
  if (!f) {
    std::cerr << "Error: Failed to write data to file: " << filename << std::endl;
    return false;
  }

  return true;
}

/**
 * @brief Converts a vector representing a tensor shape to a string.
 *
 * This function takes a vector of int64_t values representing the dimensions of
 * a tensor and returns a string in the format "dim1xdim2x...xdimN" (e.g.,
 * "1x224x224x3").
 *
 * @param shape The vector containing the dimensions of the tensor.
 * @return A string representing the shape in "dim1xdim2x...xdimN" format.
 */
inline std::string shape_to_string(const std::vector<int64_t>& shape) {
  std::ostringstream oss;
  for (size_t i = 0; i < shape.size(); ++i) {
    oss << shape[i];
    if (i + 1 < shape.size())
      oss << "x";
  }
  return oss.str();
}

/**
 * @brief Sanitizes a tensor name so it can be used as a single filename
 * component.
 *
 * Tensor names (e.g. for CPU-subgraph models) may contain path separators such
 * as "/model/head/Conv_output_0". When appended to a std::filesystem::path
 * these are interpreted as directory separators, causing file creation to fail
 * because the intermediate directories do not exist. Other characters ('\\',
 * '*', '?', '"', '<', '>', '|') and control characters are illegal or
 * reserved on common filesystems and would also cause the file open to fail.
 * Every such character is replaced with '-' and leading '-' characters are
 * dropped so the result is a valid, flat filename fragment.
 *
 * @param tensor_name The raw tensor name.
 * @return A filesystem-safe version of the tensor name.
 */
inline std::string sanitize_tensor_name(const std::string& tensor_name) {
  std::string safe_name = tensor_name;
  for (char& c : safe_name) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (c == '/' || c == '\\' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ||
        uc < 0x20 /* control chars */) {
      c = '-';
    }
  }
  // Drop leading '-' (find_first_not_of returns npos when the name is empty or
  // becomes all dashes, in which case nothing remains to keep).
  const size_t first_keep = safe_name.find_first_not_of('-');
  safe_name = (first_keep == std::string::npos) ? std::string() : safe_name.substr(first_keep);
  return safe_name;
}

/**
 * @brief Extracts the file extension from a given filename and converts it to
 * lowercase.
 * @param filename The input filename.
 * @return The file extension in lowercase, or an empty string if not found.
 */
inline std::string get_file_extension_lowercase(const std::string& filename) {
  size_t dotIndex = filename.find_last_of(".");
  if (dotIndex != std::string::npos && dotIndex + 1 < filename.size()) {
    /* Return the substring after the last dot as the file extension */
    std::string ext = filename.substr(dotIndex + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    return ext;
  }
  /* Return an empty string if no extension is found */
  return "";
}

/*
 * Batch stored in one tensor.
 *
 * vart::MemoryLayout is the layout enum only. The batch N is an element of
 * the tensor shape, so the helper takes NpuTensorInfo (layout + shape) rather
 * than MemoryLayout by itself. N-leading layouts use shape[0]. HCWNC4,
 * HCWNC8, and HCWNC16 are [H, C/group, W, N, group], so the batch is shape[3].
 * GENERIC, UNKNOWN, and an empty shape return 1. memory_layout_order is not
 * searched: the header example and the model JSON files keep order value 0
 * at the first slot.
 *
 * ONNX-only apps include this header and do not have vart-ml on the include
 * path, so the helper is compiled in only when that header is visible.
 */
#if defined(__has_include)
#  if __has_include(<vart/vart_npu_tensor.hpp>)
#    include <vart/vart_npu_tensor.hpp>

/**
 * @brief Returns the batch in one tensor, read from its memory layout and shape.
 *
 * The parameter is vart::NpuTensorInfo. vart::MemoryLayout is only the layout
 * enum, and the batch N is shape[0] or shape[3] depending on that layout.
 *
 * @param tensor Tensor metadata, including shape and memory layout.
 * @return The batch in the tensor, or 1 when the layout does not say where it is.
 */
inline uint32_t get_batch_from_memory_layout(const vart::NpuTensorInfo& tensor) {
  if (tensor.shape.empty()) {
    return 1;
  }
  switch (tensor.memory_layout) {
    case vart::MemoryLayout::NC:
    case vart::MemoryLayout::NCH:
    case vart::MemoryLayout::NHC:
    case vart::MemoryLayout::NHW:
    case vart::MemoryLayout::NWC:
    case vart::MemoryLayout::NHWC:
    case vart::MemoryLayout::NCHW:
    case vart::MemoryLayout::NHWC4:
    case vart::MemoryLayout::NHWC8:
    case vart::MemoryLayout::NC4HW4:
    case vart::MemoryLayout::NC8HW8:
    case vart::MemoryLayout::NHW16C4WC:
    case vart::MemoryLayout::NHW16WC4C:
    case vart::MemoryLayout::NH2HWC4C:
    case vart::MemoryLayout::NH2C4HWC:
      return tensor.shape[0];
    case vart::MemoryLayout::HCWNC4:
    case vart::MemoryLayout::HCWNC8:
    case vart::MemoryLayout::HCWNC16:
      return tensor.shape[3];
    case vart::MemoryLayout::GENERIC:
      return 1;
    default:
      return 1;
  }
}
#  endif
#endif

/* Board path written by setup_overlay.sh next to x_plus_ml.xclbin. */
inline constexpr const char* kBoardImageProcessingCfgPath = "/run/media/mmcblk0p1/image_processing.cfg";

/* Image-processing memory banks.
 *
 * Image-processing applications allocate their preprocess VideoFrames on the
 * XRT group indexes in image_processing.cfg. A JSON in-mem-bank or
 * out-mem-bank overrides that key. Applications that only allocate NPU
 * buffers should use the VART-ML allocator instead of this helper.
 */
struct ImageProcessingMemBanks {
  uint8_t in_mem_bank;
  uint8_t out_mem_bank;
};

/* Keys actually present in image_processing.cfg. A missing key is not an error here. */
struct ImageProcessingMemBankFile {
  bool has_in_mem_bank = false;
  bool has_out_mem_bank = false;
  uint8_t in_mem_bank = 0;
  uint8_t out_mem_bank = 0;
};

inline std::string trim_cfg_copy(const std::string& text) {
  size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return text.substr(begin, end - begin);
}

/**
 * @brief JSON in-mem-bank / out-mem-bank wins over the same key in the cfg.
 *
 * The cfg file must already have been opened. A key missing from both the JSON
 * and the cfg throws. When allow_json is false, a missing cfg key throws
 * without mentioning a JSON config.
 */
inline uint8_t resolve_preprocess_mem_bank(bool json_present, uint8_t json_value, bool cfg_present,
                                           uint8_t cfg_value, const char* key, const std::string& cfg_path,
                                           bool allow_json) {
  if (json_present) {
    return json_value;
  }
  if (cfg_present) {
    return cfg_value;
  }
  if (allow_json) {
    throw std::runtime_error(std::string(key) + " is not set in [mem-bank] of \"" + cfg_path +
                             "\" and is not set in the JSON config.");
  }
  throw std::runtime_error(std::string(key) + " is not set in [mem-bank] of \"" + cfg_path + "\".");
}

/**
 * @brief Reads an optional integer memory-bank key from a Boost property tree.
 *
 * A missing key returns false. A value outside 0..255 throws.
 */
template <typename Tree>
inline bool read_json_mem_bank(const Tree& tree, const char* key, uint8_t& value) {
  if (!tree.get_child_optional(std::string(key))) {
    return false;
  }
  const int parsed = tree.template get<int>(key);
  if (parsed < 0 || parsed > 255) {
    throw std::runtime_error(std::string(key) + " value " + std::to_string(parsed) +
                             " is out of range. Expected an integer from 0 to 255.");
  }
  value = static_cast<uint8_t>(parsed);
  return true;
}

/**
 * @brief Reads [mem-bank] from image_processing.cfg.
 *
 * The file is opened even when the JSON sets both banks. A missing file is an
 * error. A missing key is reported by the corresponding has_* flag. A value
 * that is not an integer in 0..255 throws.
 *
 * @param path Path of the image_processing.cfg on the board.
 */
inline ImageProcessingMemBankFile read_image_processing_mem_banks(const std::string& path) {
  std::ifstream cfg(path);
  if (!cfg) {
    throw std::runtime_error("image_processing.cfg not found at \"" + path + "\".");
  }

  ImageProcessingMemBankFile result;

  bool in_section = false;
  std::string line;
  while (std::getline(cfg, line)) {
    const auto comment = line.find('#');
    if (comment != std::string::npos) {
      line = line.substr(0, comment);
    }
    line = trim_cfg_copy(line);
    if (line.empty()) {
      continue;
    }
    if (line.front() == '[') {
      in_section = (line == "[mem-bank]");
      continue;
    }
    if (!in_section) {
      continue;
    }
    const auto colon = line.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key = trim_cfg_copy(line.substr(0, colon));
    const std::string value = trim_cfg_copy(line.substr(colon + 1));
    if (key != "in-mem-bank" && key != "out-mem-bank") {
      continue;
    }
    try {
      size_t consumed = 0;
      const unsigned long parsed = std::stoul(value, &consumed);
      if (consumed != value.size() || parsed > 255ul) {
        throw std::invalid_argument("out of range");
      }
      if (key == "in-mem-bank") {
        result.in_mem_bank = static_cast<uint8_t>(parsed);
        result.has_in_mem_bank = true;
      } else {
        result.out_mem_bank = static_cast<uint8_t>(parsed);
        result.has_out_mem_bank = true;
      }
    } catch (const std::exception&) {
      throw std::runtime_error("Invalid " + key + " value \"" + value + "\" in " + path +
                               ". Expected an integer from 0 to 255.");
    }
  }
  return result;
}

/**
 * @brief Reads both [mem-bank] keys from image_processing.cfg.
 *
 * A missing file, a missing key, or a value that is not an integer in 0..255
 * throws. Use read_image_processing_mem_banks() when a JSON key may override
 * a missing cfg key.
 *
 * @param path Path of the image_processing.cfg on the board.
 * @return The input and output memory-group indexes from that file.
 */
inline ImageProcessingMemBanks load_image_processing_mem_banks(const std::string& path) {
  const ImageProcessingMemBankFile file = read_image_processing_mem_banks(path);
  return ImageProcessingMemBanks{
      resolve_preprocess_mem_bank(false, 0, file.has_in_mem_bank, file.in_mem_bank, "in-mem-bank", path, false),
      resolve_preprocess_mem_bank(false, 0, file.has_out_mem_bank, file.out_mem_bank, "out-mem-bank", path, false)};
}

/* Result of applying a JSON override on top of image_processing.cfg. */
struct ResolvedImageProcessingMemBanks {
  std::string cfg_path;
  uint8_t in_mem_bank;
  uint8_t out_mem_bank;
  bool in_from_json;
  bool out_from_json;
};

/**
 * @brief Resolves preprocess memory banks for an image-processing application.
 *
 * Opens the cfg at preprocess-config.kernel-config, or
 * kBoardImageProcessingCfgPath when that field is absent. The file must exist
 * even when the JSON sets both banks. A JSON key wins over the same cfg key.
 * A key missing from both throws.
 */
template <typename Tree>
inline ResolvedImageProcessingMemBanks resolve_image_processing_mem_banks(const Tree& config) {
  ResolvedImageProcessingMemBanks resolved;
  uint8_t json_in = 0;
  uint8_t json_out = 0;
  resolved.in_from_json = read_json_mem_bank(config, "preprocess-config.in-mem-bank", json_in);
  resolved.out_from_json = read_json_mem_bank(config, "preprocess-config.out-mem-bank", json_out);
  resolved.cfg_path = config.template get<std::string>("preprocess-config.kernel-config",
                                                       std::string(kBoardImageProcessingCfgPath));
  const ImageProcessingMemBankFile cfg_banks = read_image_processing_mem_banks(resolved.cfg_path);
  resolved.in_mem_bank = resolve_preprocess_mem_bank(resolved.in_from_json, json_in, cfg_banks.has_in_mem_bank,
                                                     cfg_banks.in_mem_bank, "in-mem-bank", resolved.cfg_path, true);
  resolved.out_mem_bank =
      resolve_preprocess_mem_bank(resolved.out_from_json, json_out, cfg_banks.has_out_mem_bank, cfg_banks.out_mem_bank,
                                  "out-mem-bank", resolved.cfg_path, true);
  return resolved;
}
