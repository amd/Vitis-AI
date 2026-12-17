/*
 * Copyright 2026 Advanced Micro Devices Inc.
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

/*
 * neon_json implementation backed by nlohmann/json.
 *
 * Parsing is delegated to nlohmann; the result is converted into the
 * neon_json_t linked-list tree that the C kernel code walks through the
 * accessor functions below.  This eliminates the hand-rolled parser that
 * previously lived in neon_json.c while keeping the C API unchanged.
 */

#include "neon_json.h"

#include "utils/json_parser.h"

#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>

using json = nlohmann::json;

/* ---- helpers ------------------------------------------------------------- */

static neon_json_t* new_value(neon_json_type_t type)
{
	neon_json_t* const v = static_cast<neon_json_t*>(std::calloc(1, sizeof(*v)));

	if (v != nullptr)
		v->type = type;
	return v;
}

/* Recursively convert a nlohmann tree into a neon_json_t tree. */
static neon_json_t* convert(const json& j)
{
	neon_json_t* v = nullptr;

	if (j.is_null())
	{
		v = new_value(NEON_JSON_NULL);
	}
	else if (j.is_boolean())
	{
		v = new_value(NEON_JSON_BOOL);
		if (v != nullptr)
			v->number = j.get<bool>() ? 1.0 : 0.0;
	}
	else if (j.is_number())
	{
		v = new_value(NEON_JSON_NUMBER);
		if (v != nullptr)
			v->number = j.get<double>();
	}
	else if (j.is_string())
	{
		v = new_value(NEON_JSON_STRING);
		if (v != nullptr)
		{
			const std::string& s = j.get_ref<const std::string&>();
			v->string            = static_cast<char*>(std::malloc(s.size() + 1));
			if (v->string == nullptr)
			{
				std::free(v);
				return nullptr;
			}
			std::memcpy(v->string, s.c_str(), s.size() + 1);
		}
	}
	else if (j.is_array())
	{
		v = new_value(NEON_JSON_ARRAY);
		if (v == nullptr)
			return nullptr;
		v->count          = j.size();
		neon_json_t* last = nullptr;
		for (const auto& el : j)
		{
			neon_json_t* child = convert(el);
			if (child == nullptr)
			{
				neon_json_free(v);
				return nullptr;
			}
			if (last != nullptr)
				last->next = child;
			else
				v->child = child;
			last = child;
		}
	}
	else if (j.is_object())
	{
		v = new_value(NEON_JSON_OBJECT);
		if (v == nullptr)
			return nullptr;
		v->count          = j.size();
		neon_json_t* last = nullptr;
		for (const auto& [k, val] : j.items())
		{
			neon_json_t* child = convert(val);
			if (child == nullptr)
			{
				neon_json_free(v);
				return nullptr;
			}
			child->key = static_cast<char*>(std::malloc(k.size() + 1));
			if (child->key == nullptr)
			{
				neon_json_free(child);
				neon_json_free(v);
				return nullptr;
			}
			std::memcpy(child->key, k.c_str(), k.size() + 1);

			if (last != nullptr)
				last->next = child;
			else
				v->child = child;
			last = child;
		}
	}

	return v;
}

/* ---- public API ---------------------------------------------------------- */

extern "C"
{
	neon_json_t* neon_json_parse(const char* text, size_t len)
	{
		json j = json::parse(text, text + len, nullptr, false);

		if (j.is_discarded())
			return nullptr;
		return convert(j);
	}

	neon_json_t* neon_json_parse_file(const char* path)
	{
		std::ifstream f(path, std::ios::binary);

		if (!f)
			return nullptr;

		json j = json::parse(f, nullptr, false);

		if (j.is_discarded())
			return nullptr;
		return convert(j);
	}

	void neon_json_free(neon_json_t* v)
	{
		while (v != nullptr)
		{
			neon_json_t* const next = v->next;

			neon_json_free(v->child);
			std::free(v->string);
			std::free(v->key);
			std::free(v);
			v = next;
		}
	}

	const neon_json_t* neon_json_get(const neon_json_t* obj, const char* key)
	{
		if (obj == nullptr || obj->type != NEON_JSON_OBJECT)
			return nullptr;
		for (const neon_json_t* m = obj->child; m != nullptr; m = m->next)
			if (std::strcmp(m->key, key) == 0)
				return m;
		return nullptr;
	}

	const neon_json_t* neon_json_at(const neon_json_t* arr, size_t i)
	{
		if (arr == nullptr || arr->type != NEON_JSON_ARRAY)
			return nullptr;

		const neon_json_t* e = arr->child;
		while (e != nullptr && i-- > 0)
			e = e->next;
		return e;
	}

	int neon_json_get_int(const neon_json_t* obj, const char* key, int* out)
	{
		const neon_json_t* const v = neon_json_get(obj, key);

		if (v == nullptr || v->type != NEON_JSON_NUMBER || v->number != std::floor(v->number)
		    || v->number < INT_MIN || v->number > INT_MAX)
			return -1;
		*out = static_cast<int>(v->number);
		return 0;
	}

	int neon_json_get_float(const neon_json_t* obj, const char* key, float* out)
	{
		const neon_json_t* const v = neon_json_get(obj, key);

		if (v == nullptr || v->type != NEON_JSON_NUMBER || !std::isfinite(static_cast<float>(v->number)))
			return -1;
		*out = static_cast<float>(v->number);
		return 0;
	}

	const char* neon_json_get_string(const neon_json_t* obj, const char* key)
	{
		const neon_json_t* const v = neon_json_get(obj, key);

		return v != nullptr && v->type == NEON_JSON_STRING ? v->string : nullptr;
	}

} /* extern "C" */
