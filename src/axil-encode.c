#include <ctype.h>
#include <errno.h>
#if !defined(__ANDROID__) || (defined(__ANDROID_API__) && __ANDROID_API__ >= 28)
#if !(defined(__APPLE__) && defined(__MACH__))
#include <iconv.h>
#define AXIL_HAVE_ICONV 1
#endif
#endif
#include <locale.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <ttypt/iso_json.h>
#include "../include/ttypt/axil.h"

static int hex_digit_value(int ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	if (ch >= 'A' && ch <= 'F')
		return ch - 'A' + 10;
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	return -1;
}

int axil_url_encode(const char *in, char *out, size_t outlen)
{
	size_t j = 0;

	for (size_t i = 0; in[i] && j + 4 < outlen; i++) {
		unsigned char c = (unsigned char)in[i];

		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
		{
			out[j++] = c;
		} else {
			j += snprintf(out + j, outlen - j, "%%%02X", c);
		}
	}

	out[j] = '\0';
	return (int)j;
}

size_t axil_url_decode(const char *src, size_t src_len,
                      char *out, size_t out_len)
{
	size_t si;
	size_t oi;

	if (!out || out_len == 0)
		return 0;

	oi = 0;
	for (si = 0; si < src_len && oi + 1 < out_len; si++) {
		if (src[si] == '+') {
			out[oi++] = ' ';
			continue;
		}
		if (src[si] == '%' && si + 2 < src_len) {
			int hi;
			int lo;

			hi = hex_digit_value(src[si + 1]);
			lo = hex_digit_value(src[si + 2]);
			if (hi >= 0 && lo >= 0) {
				out[oi++] = (char)((hi << 4) | lo);
				si += 2;
				continue;
			}
		}
		out[oi++] = src[si];
	}
	out[oi] = '\0';
	return oi;
}

int axil_json_escape(const char *in, char *out, size_t outlen)
{
	iso_json_escape(in, out, outlen);
	return 0;
}

#ifdef AXIL_HAVE_ICONV
static iconv_t slug_cd = (iconv_t)-1;
static int slug_ready;

static void slug_init(void)
{
	const char *lc;

	if (slug_ready)
		return;
	slug_ready = 1;
	lc = setlocale(LC_CTYPE, "");
	if (!lc || !strstr(lc, "UTF-8")) {
		if (!setlocale(LC_CTYPE, "C.UTF-8") &&
		    !setlocale(LC_CTYPE, "en_US.UTF-8"))
			setlocale(LC_CTYPE, "pt_PT.UTF-8");
	}
	slug_cd = iconv_open("ASCII//TRANSLIT", "UTF-8");
}
#else
static size_t slug_utf8_latin1_ascii(const char *src, size_t src_len,
                                     char *dst, size_t dst_cap)
{
	/* Latin-1 supplement U+00C0..U+00FF (UTF-8 0xC3 0x80..0xBF) folded to ASCII */
	static const char latin1_map[65] =
		"aaaaaaaceeeeiiiidnooooo ouuuuyts"
		"aaaaaaaceeeeiiiidnooooo ouuuuy y";
	size_t si = 0, di = 0;

	while (si < src_len && di < dst_cap) {
		unsigned char c = (unsigned char)src[si];
		if (c < 0x80) {
			dst[di++] = (char)c;
			si++;
		} else if (c == 0xC3 && si + 1 < src_len) {
			unsigned char c2 = (unsigned char)src[si + 1];
			if (c2 >= 0x80 && c2 <= 0xBF) {
				char m = latin1_map[c2 - 0x80];
				if (m != ' ')
					dst[di++] = m;
			}
			si += 2;
		} else {
			si++;
		}
	}
	return di;
}
#endif

int axil_slugify(const char *title, size_t title_len,
                char *result, size_t result_len)
{
	size_t written;
	char *r_ptr = result;
	char *w_ptr = result;
	size_t i;

	if (!title || !result || result_len == 0)
		return -1;

#ifdef AXIL_HAVE_ICONV
	slug_init();

	if (slug_cd != (iconv_t)-1) {
		char *in = (char *)title;
		size_t in_len = title_len;
		char *out = result;
		size_t out_len = result_len - 1;

		while (in_len > 0 && out_len > 0) {
			size_t res =
			        iconv(slug_cd, (void *)&in, &in_len, &out, &out_len);
			if (res != (size_t)-1)
				continue;
			if (errno != EILSEQ && errno != EINVAL)
				break;
			in++;
			in_len--;
			iconv(slug_cd, NULL, NULL, &out, &out_len);
		}
		written = (size_t)(out - result);
	} else {
		size_t to_copy =
		        title_len < result_len ? title_len : result_len - 1;
		memcpy(result, title, to_copy);
		written = to_copy;
	}
#else
	written = slug_utf8_latin1_ascii(title, title_len, result, result_len - 1);
#endif

	for (i = 0; i < written; i++) {
		char c = r_ptr[i];
		if (c == ' ')
			*w_ptr++ = '_';
		else if (c >= 'A' && c <= 'Z')
			*w_ptr++ = c + 32;
		else if ((c >= 'a' && c <= 'z') ||
		         (c >= '0' && c <= '9') || c == '_')
			*w_ptr++ = c;
	}
	*w_ptr = '\0';

	if (w_ptr == result)
		snprintf(result, result_len, "item");

	return 0;
}
