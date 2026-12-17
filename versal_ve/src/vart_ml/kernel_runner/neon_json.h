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
 * A minimal C-linkage JSON reader for the neon_kernel.json sidecar a snapshot
 * carries beside a node the export matched to a kernel.
 *
 * The kernel sources are plain C, so they cannot #include nlohmann directly.
 * This header provides an extern "C" API they can use; the implementation
 * (neon_json.cpp) delegates to nlohmann for parsing and converts the result
 * into the neon_json_t tree that callers walk with the accessors below.
 */

#ifndef NEON_JSON_H
#define NEON_JSON_H

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define NEON_JSON_MAX_DEPTH 32

	typedef enum
	{
		NEON_JSON_NULL = 0,
		NEON_JSON_BOOL,
		NEON_JSON_NUMBER,
		NEON_JSON_STRING,
		NEON_JSON_ARRAY,
		NEON_JSON_OBJECT
	} neon_json_type_t;

	typedef struct neon_json neon_json_t;

	struct neon_json
	{
		neon_json_type_t type;
		double           number; /* NUMBER, and BOOL as 0 or 1 */
		char*            string; /* STRING */
		char*            key;    /* the member's name when the parent is an OBJECT */
		neon_json_t*     child;  /* first element or member of an ARRAY or OBJECT */
		neon_json_t*     next;   /* next sibling */
		size_t           count;  /* elements or members of an ARRAY or OBJECT */
	};

	/* Parses a whole file. NULL when it cannot be read or is not valid JSON. */
	neon_json_t* neon_json_parse_file(const char* path);

	/* Parses `len` bytes of text. NULL when they are not valid JSON. */
	neon_json_t* neon_json_parse(const char* text, size_t len);

	void neon_json_free(neon_json_t* v);

	/* The member `key` of an object, NULL when `obj` is not an object or has none. */
	const neon_json_t* neon_json_get(const neon_json_t* obj, const char* key);

	/* Element `i` of an array, NULL past its end. */
	const neon_json_t* neon_json_at(const neon_json_t* arr, size_t i);

	/*
	 * The member `key` of an object read as one type. Return 0 on success and
	 * non-zero when the member is missing or of another type, leaving `out`
	 * untouched. An int has to be a whole number that fits, a float a number
	 * that stays finite once narrowed.
	 */
	int neon_json_get_int(const neon_json_t* obj, const char* key, int* out);
	int neon_json_get_float(const neon_json_t* obj, const char* key, float* out);

	/* The member `key` as a string, NULL when it is missing or not one. */
	const char* neon_json_get_string(const neon_json_t* obj, const char* key);

#ifdef __cplusplus
}
#endif

#endif /* NEON_JSON_H */
