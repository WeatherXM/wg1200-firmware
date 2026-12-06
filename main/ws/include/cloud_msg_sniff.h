#pragma once

// Allocation-free sniff of a Cloud Bridge WebSocket message.
//
// The WebSocket event handler runs on the 8 KB esp_websocket_client task and only has to
// decide whether a message is an RPC and, when the device is busy, which request id to
// refuse. Building a cJSON tree for that puts one node per JSON value in internal RAM
// (every node is below CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL). This scanner walks the
// top-level object in place instead: no heap, no recursion, fixed stack use. The worker
// task still does the full cJSON parse and remains the only place a message is validated.
//
// Header-only and free of ESP-IDF includes so tools/cloud_msg_sniff_test can build it on
// the host.

#include <stddef.h>
#include <string.h>

namespace CloudMsgSniff {

struct Result {
	// Top-level "type" when it is a plain string that fits; empty otherwise.
	char type[24];
	// Raw (still JSON-escaped) request id: "id" when that is a string, else "req_id".
	// Empty when absent, too long or not safe to echo back verbatim.
	char id[65];
	// False when the text is not a JSON object the scanner can follow, or when a top-level
	// key or the "type" value uses a backslash escape. Such a message cannot be classified
	// here the way the worker's cJSON parse would classify it, so the caller drops it.
	bool ok;
};

namespace detail {

inline const char *skip_ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
		++p;
	}
	return p;
}

// `p` points at the opening quote. Returns the position after the closing quote.
inline const char *skip_string(const char *p)
{
	for (++p; *p != '\0'; ++p) {
		if (*p == '\\') {
			if (p[1] == '\0') {
				return nullptr;
			}
			++p;
		} else if (*p == '"') {
			return p + 1;
		}
	}
	return nullptr;
}

// Returns the position after the value starting at `p`. Nested containers are skipped
// with a depth counter, so stack use does not depend on the input.
inline const char *skip_value(const char *p)
{
	if (*p == '"') {
		return skip_string(p);
	}
	if (*p == '{' || *p == '[') {
		size_t depth = 0;
		while (*p != '\0') {
			if (*p == '"') {
				p = skip_string(p);
				if (p == nullptr) {
					return nullptr;
				}
				continue;
			}
			if (*p == '{' || *p == '[') {
				++depth;
			} else if (*p == '}' || *p == ']') {
				if (--depth == 0) {
					return p + 1;
				}
			}
			++p;
		}
		return nullptr;
	}
	const char *start = p;
	while (*p != '\0' && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\t' && *p != '\r' &&
	       *p != '\n') {
		++p;
	}
	return p == start ? nullptr : p;
}

inline bool key_is(const char *key, size_t len, const char *name)
{
	return strlen(name) == len && memcmp(key, name, len) == 0;
}

// Copies a raw string body when it fits and can be echoed inside a JSON string unchanged.
inline void copy_raw(char *dst, size_t dst_size, const char *src, size_t len, bool allow_escapes)
{
	dst[0] = '\0';
	if (len >= dst_size) {
		return;
	}
	for (size_t i = 0; i < len; ++i) {
		unsigned char c = static_cast<unsigned char>(src[i]);
		if (c < 0x20 || (!allow_escapes && c == '\\')) {
			return;
		}
	}
	memcpy(dst, src, len);
	dst[len] = '\0';
}

} // namespace detail

// `json` must be NUL-terminated. For duplicate keys the first one wins, as with
// cJSON_GetObjectItemCaseSensitive().
inline Result sniff(const char *json)
{
	Result out;
	memset(&out, 0, sizeof(out));
	if (json == nullptr) {
		return out;
	}

	char req_id[sizeof(out.id)] = {};
	bool seen_type = false;
	bool seen_id = false;
	bool seen_req_id = false;
	bool id_is_string = false;

	const char *p = detail::skip_ws(json);
	if (*p != '{') {
		return out;
	}
	p = detail::skip_ws(p + 1);
	if (*p != '}') {
		for (;;) {
			if (*p != '"') {
				return out;
			}
			const char *key = p + 1;
			const char *key_end = detail::skip_string(p);
			if (key_end == nullptr) {
				return out;
			}
			size_t key_len = static_cast<size_t>(key_end - 1 - key);
			if (memchr(key, '\\', key_len) != nullptr) {
				return out;
			}
			p = detail::skip_ws(key_end);
			if (*p != ':') {
				return out;
			}
			p = detail::skip_ws(p + 1);
			const char *val_end = detail::skip_value(p);
			if (val_end == nullptr) {
				return out;
			}
			bool is_string = *p == '"';
			const char *raw = p + 1;
			size_t raw_len = is_string ? static_cast<size_t>(val_end - 1 - raw) : 0;

			if (!seen_type && detail::key_is(key, key_len, "type")) {
				seen_type = true;
				if (is_string) {
					if (memchr(raw, '\\', raw_len) != nullptr) {
						return out;
					}
					detail::copy_raw(out.type, sizeof(out.type), raw, raw_len, false);
				}
			} else if (!seen_id && detail::key_is(key, key_len, "id")) {
				seen_id = true;
				id_is_string = is_string;
				if (is_string) {
					detail::copy_raw(out.id, sizeof(out.id), raw, raw_len, true);
				}
			} else if (!seen_req_id && detail::key_is(key, key_len, "req_id")) {
				seen_req_id = true;
				if (is_string) {
					detail::copy_raw(req_id, sizeof(req_id), raw, raw_len, true);
				}
			}

			p = detail::skip_ws(val_end);
			if (*p == ',') {
				p = detail::skip_ws(p + 1);
				continue;
			}
			if (*p == '}') {
				break;
			}
			return out;
		}
	}

	if (!id_is_string) {
		memcpy(out.id, req_id, sizeof(out.id));
	}
	out.ok = true;
	return out;
}

inline bool is_rpc(const Result &r)
{
	return r.ok && (strcmp(r.type, "bridge.req") == 0 || strcmp(r.type, "cmd") == 0 || strcmp(r.type, "invoke") == 0);
}

} // namespace CloudMsgSniff
