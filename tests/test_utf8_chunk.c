/*
 * Regression test for JSON_TOKENER_VALIDATE_UTF8 with incremental parsing.
 *
 * Before the fix, the UTF-8 decoder state was a local variable of a single
 * json_tokener_parse_ex() call, so a multi-byte character split across two
 * chunks was rejected as json_tokener_error_parse_utf8_string (and a pending
 * sequence at the end of a chunk was turned into a fatal error even though
 * more input was expected).  The decoder state is now carried in the
 * tokener across calls, so:
 *
 *   - every legal document parses to the same value under every chunking,
 *     both when chunk lengths exclude the terminating NUL and when the final
 *     chunk includes it (the convention documented for parse_ex);
 *   - every malformed UTF-8 document is still rejected under every chunking;
 *   - a tokener reused across documents, or reset after a failed parse,
 *     handles the next input independently;
 *   - no per-chunk state or allocation accumulates.
 *
 * The test exits non-zero if any expectation fails.  Its stdout is compared
 * against test_utf8_chunk.expected by the *.test harness.
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json.h"
#include "json_tokener.h"

static int g_checks;
static int g_failures;

#define CHECK(cond, ...)                                                         \
	do {                                                                     \
		g_checks++;                                                      \
		if (!(cond))                                                     \
		{                                                                \
			g_failures++;                                            \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);             \
			printf(__VA_ARGS__);                                     \
			printf("\n");                                            \
		}                                                                \
	} while (0)

static char *object_to_string(struct json_object *obj)
{
	if (!obj)
		return strdup("(null)");
	return strdup(json_object_to_json_string(obj));
}

/*
 * Drive a tokener through the bytes of `doc` (length dlen).  When include_nul
 * is set, the terminating '\0' is appended to the byte stream and the last
 * chunk may contain it.  Chunks are at most `chunk` bytes.  Returns the final
 * error and stores the serialized result in *out_str (may be NULL).  The
 * returned object is released inside this helper.
 */
static void parse_in_chunks(const char *doc, size_t dlen, int chunk,
                           int include_nul, struct json_tokener *tok,
                           enum json_tokener_error *out_err, char **out_str)
{
	struct json_object *obj = NULL;
	enum json_tokener_error err = json_tokener_continue;
	size_t total = dlen + (include_nul ? 1 : 0);
	size_t off = 0;

	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);
	while (off < total)
	{
		size_t remaining = total - off;
		int len = (int)((size_t)chunk < remaining ? (size_t)chunk : remaining);
		obj = json_tokener_parse_ex(tok, doc + off, len);
		err = json_tokener_get_error(tok);
		if (err != json_tokener_continue)
			break;
		off += (size_t)len;
	}
	*out_err = err;
	*out_str = object_to_string(obj);
	if (obj)
		json_object_put(obj);
}

static void check_valid_all_splits(const char *name, const char *doc)
{
	size_t dlen = strlen(doc);
	struct json_tokener *ref_tok = json_tokener_new();
	struct json_object *ref_obj;
	char *ref_str;
	enum json_tokener_error ref_err;

	json_tokener_set_flags(ref_tok, JSON_TOKENER_VALIDATE_UTF8);
	ref_obj = json_tokener_parse_ex(ref_tok, doc, (int)dlen + 1);
	ref_err = json_tokener_get_error(ref_tok);
	ref_str = object_to_string(ref_obj);
	CHECK(ref_err == json_tokener_success && ref_obj != NULL,
	      "[%s] all-at-once reference failed: %s", name,
	      json_tokener_error_desc(ref_err));
	if (ref_obj)
		json_object_put(ref_obj);
	json_tokener_free(ref_tok);

	for (int chunk = 1; chunk <= (int)dlen + 1; chunk++)
	{
		enum json_tokener_error err;
		char *s;
		struct json_tokener *tok = json_tokener_new();

		parse_in_chunks(doc, dlen, chunk, 0, tok, &err, &s);
		CHECK(err == json_tokener_success && s != NULL &&
		          ref_str != NULL && strcmp(s, ref_str) == 0,
		      "[%s] exact-length chunk=%d: err=%s got=%s ref=%s", name,
		      chunk, json_tokener_error_desc(err), s ? s : "(null)", ref_str);
		free(s);
		json_tokener_free(tok);

		tok = json_tokener_new();
		parse_in_chunks(doc, dlen, chunk, 1, tok, &err, &s);
		CHECK(err == json_tokener_success && s != NULL &&
		          ref_str != NULL && strcmp(s, ref_str) == 0,
		      "[%s] NUL-inclusive chunk=%d: err=%s got=%s ref=%s", name,
		      chunk, json_tokener_error_desc(err), s ? s : "(null)", ref_str);
		free(s);
		json_tokener_free(tok);
	}
	free(ref_str);
	printf("valid   %-28s %zu bytes, chunks 1..%zu (exact + NUL)\n", name, dlen, dlen + 1);
}

static void check_invalid_all_splits(const char *name, const char *doc)
{
	size_t dlen = strlen(doc);

	for (int chunk = 1; chunk <= (int)dlen + 1; chunk++)
	{
		enum json_tokener_error err;
		char *s;
		struct json_tokener *tok = json_tokener_new();

		/* The NUL-inclusive stream is the way a caller signals true end
		 * of input; a truncated sequence is then rejected. */
		parse_in_chunks(doc, dlen, chunk, 1, tok, &err, &s);
		CHECK(err == json_tokener_error_parse_utf8_string,
		      "[%s] chunk=%d: expected utf8 error, got %s (%s)", name, chunk,
		      json_tokener_error_desc(err), s ? s : "(null)");
		free(s);
		json_tokener_free(tok);
	}
	printf("invalid %-28s rejected for chunks 1..%zu\n", name, dlen + 1);
}

/* Mirror apps/json_parse's 32768-byte read window with a 3-byte sequence
 * straddling the boundary (lead + first continuation in the first read, the
 * final continuation in the next). */
static void check_read_boundary(void)
{
	static char big[40000];
	size_t pos = 0;
	struct json_object *ref_obj;
	char *ref_str;
	struct json_tokener *tok;
	struct json_object *obj;
	enum json_tokener_error err;
	char *s;

	big[pos++] = '"';
	while (pos < 32766)
		big[pos++] = 'A';
	memcpy(big + pos, "\xe4\xb8\x96", 3); /* U+4E16, crosses offset 32768 */
	pos += 3;
	while (pos < sizeof(big) - 2)
		big[pos++] = 'B';
	big[pos++] = '"';
	big[pos] = '\0';

	ref_obj = json_tokener_parse(big);
	ref_str = object_to_string(ref_obj);
	CHECK(ref_obj != NULL, "boundary reference parse failed");
	if (ref_obj)
		json_object_put(ref_obj);

	tok = json_tokener_new();
	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);

	obj = json_tokener_parse_ex(tok, big, 32768);
	err = json_tokener_get_error(tok);
	CHECK(obj == NULL && err == json_tokener_continue,
	      "boundary first read: expected continue, got obj=%p err=%s", (void *)obj,
	      json_tokener_error_desc(err));
	if (obj)
		json_object_put(obj);

	obj = json_tokener_parse_ex(tok, big + 32768, (int)(pos - 32768));
	err = json_tokener_get_error(tok);
	s = object_to_string(obj);
	CHECK(err == json_tokener_success && obj != NULL &&
	          ref_str != NULL && strcmp(s, ref_str) == 0,
	      "boundary second read: err=%s got=%s ref=%s",
	      json_tokener_error_desc(err), s ? s : "(null)", ref_str);
	free(s);
	if (obj)
		json_object_put(obj);
	free(ref_str);
	json_tokener_free(tok);
	printf("boundary 32768               3-byte char split across two reads\n");
}

static void check_reuse_and_reset(void)
{
	static const char *docs[] = {
		"\"\xe4\xb8\x96\"",
		"{\"\xe7\x95\x8c\":1}",
		"[\"\xc3\xa4\",\"\xf0\x9f\x98\x80\"]",
		"\"ascii only\"",
	};
	struct json_tokener *tok = json_tokener_new();
	int round, di;

	/* Reuse one tokener across many documents, feeding each one byte at a
	 * time (no explicit reset between successful documents). */
	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);
	for (round = 0; round < 100; round++)
	{
		for (di = 0; di < (int)(sizeof(docs) / sizeof(docs[0])); di++)
		{
			const char *d = docs[di];
			size_t dl = strlen(d);
			size_t off = 0;
			struct json_object *obj = NULL;
			enum json_tokener_error err = json_tokener_continue;

			while (off < dl)
			{
				obj = json_tokener_parse_ex(tok, d + off, 1);
				err = json_tokener_get_error(tok);
				if (err != json_tokener_continue)
					break;
				off++;
			}
			CHECK(err == json_tokener_success && obj != NULL,
			      "reuse round=%d doc=%d: err=%s", round, di,
			      json_tokener_error_desc(err));
			if (obj)
				json_object_put(obj);
		}
	}
	json_tokener_free(tok);

	/* A fatal UTF-8 failure must not poison the next parse after reset. */
	tok = json_tokener_new();
	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);
	for (round = 0; round < 200; round++)
	{
		const char *bad = "\"\xed\xa0\x80\""; /* unpaired surrogate */
		const char *good = "\"\xe4\xb8\x96\xe7\x95\x8c\"";
		struct json_object *bad_obj =
		    json_tokener_parse_ex(tok, bad, (int)strlen(bad) + 1);
		enum json_tokener_error err = json_tokener_get_error(tok);
		CHECK(err == json_tokener_error_parse_utf8_string && bad_obj == NULL,
		      "failure cycle %d: expected utf8 error, got %s obj=%p", round,
		      json_tokener_error_desc(err), (void *)bad_obj);
		if (bad_obj)
			json_object_put(bad_obj);

		json_tokener_reset(tok);
		struct json_object *good_obj =
		    json_tokener_parse_ex(tok, good, (int)strlen(good) + 1);
		err = json_tokener_get_error(tok);
		CHECK(err == json_tokener_success && good_obj != NULL,
		      "post-reset cycle %d: err=%s", round,
		      json_tokener_error_desc(err));
		if (good_obj)
			json_object_put(good_obj);
	}
	json_tokener_free(tok);

	/* A chunk boundary that leaves a partial sequence pending, followed by
	 * reset and a brand-new document, must start the validator fresh. */
	tok = json_tokener_new();
	json_tokener_set_flags(tok, JSON_TOKENER_VALIDATE_UTF8);
	{
		struct json_object *obj = json_tokener_parse_ex(tok, "\"\xe4", 2);
		enum json_tokener_error err = json_tokener_get_error(tok);
		CHECK(obj == NULL && err == json_tokener_continue,
		      "pending chunk: expected continue, got %s",
		      json_tokener_error_desc(err));
		json_tokener_reset(tok);
		obj = json_tokener_parse_ex(tok, "\"A\"", 3);
		err = json_tokener_get_error(tok);
		CHECK(err == json_tokener_success && obj != NULL &&
		          strcmp(json_object_to_json_string(obj), "\"A\"") == 0,
		      "parse after reset of pending state: err=%s",
		      json_tokener_error_desc(err));
		if (obj)
			json_object_put(obj);
	}
	json_tokener_free(tok);
	printf("reuse/reset                 100 rounds byte-at-a-time + 200 fail/reset cycles\n");
}

int main(void)
{
	static const char *valid_docs[] = {
		"\"hello\"",
		"\"\xc3\xa4\"",
		"\"\xe4\xb8\x96\xe7\x95\x8c\"",
		"\"\xcf\x80\xcf\x86\"",
		"\"\xf0\xa5\x91\x95\"",
		"\"\xf0\x9f\x98\x80\"",
		"{\"\xe4\xb8\x96\":\"\xe7\x95\x8c\"}",
		"{\"k\":{\"\xe4\xb8\x96\":[1,\"\xc3\xa4\",{\"x\":\"\xf0\x9f\x98\x80\"}]}}",
		"[\"a\",\"\xc3\xa4\",1,true,null,\"\xf0\x9f\x98\x80\"]",
		"  \t\n\"\xe4\xb8\x96\xe7\x95\x8c\"  \r\n",
		"\"\\u4e16\\u754c \xe4\xb8\x96 \\\"q\\\"\"",
		"\"\xe4\xb8\x96\xe7\x95\x8c\xe4\xb8\x96\xe7\x95\x8c"
		"\xe4\xb8\x96\xe7\x95\x8c\xe4\xb8\x96\xe7\x95\x8c\"",
	};
	static const char *invalid_docs[] = {
		"\"\xe4\xb8\x4e\"",
		"\"\x96\xe7\x95\x8c\"",
		"\"\xc0\x80\"",
		"\"\xe0\x80\x80\"",
		"\"\xed\xa0\x80\"",
		"\"\xed\xbf\xbf\"",
		"\"\xf4\x90\x80\x80\"",
		"\"\xf5\x80\x80\x80\"",
		"\"\xe4\xb8\"",
		"\"\xf0\x9f\x98\"",
		"\"\xc0\xee\xc5\xf4\"",
	};
	size_t i;

	for (i = 0; i < sizeof(valid_docs) / sizeof(valid_docs[0]); i++)
		check_valid_all_splits("valid", valid_docs[i]);
	for (i = 0; i < sizeof(invalid_docs) / sizeof(invalid_docs[0]); i++)
		check_invalid_all_splits("invalid", invalid_docs[i]);
	check_read_boundary();
	check_reuse_and_reset();

	if (g_failures != 0)
	{
		printf("FAIL test_utf8_chunk: %d of %d checks failed\n", g_failures, g_checks);
		return 1;
	}
	printf("PASS test_utf8_chunk: %d checks passed\n", g_checks);
	return 0;
}
