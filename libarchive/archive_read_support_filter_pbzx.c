/*-
 * Copyright (c) 2026 Corentin Kerisit
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer
 *    in this position and unchanged.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR(S) ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR(S) BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "archive_platform.h"

#ifdef HAVE_ERRNO_H
#include <errno.h>
#endif
#ifdef HAVE_STDLIB_H
#include <stdlib.h>
#endif
#ifdef HAVE_STRING_H
#include <string.h>
#endif

#if HAVE_LZMA_H && HAVE_LIBLZMA
#include <lzma.h>
#endif

#include "archive.h"
#include "archive_endian.h"
#include "archive_private.h"
#include "archive_read_private.h"

#define PBZX_MAGIC "pbzx"
#define PBZX_MAGIC_LEN 4
#define PBZX_MAX_BLOCK (16U * 1024U * 1024U)
/* Allow for XZ framing overhead, including small incompressible chunks. */
#define PBZX_STORED_OVERHEAD (1024U * 1024U)
#define PBZX_DECODER_LIMIT (128U * 1024U * 1024U)

struct pbzx {
	uint64_t	block_size;
	unsigned char	*stored;
	unsigned char	*decoded;
	int		started;
	int		have_chunk;
	int		legacy_final;
};

static int	pbzx_bidder_bid(struct archive_read_filter_bidder *,
		    struct archive_read_filter *);
static int	pbzx_bidder_init(struct archive_read_filter *);

static ssize_t	pbzx_filter_read(struct archive_read_filter *,
		    const void **);
static int	pbzx_filter_close(struct archive_read_filter *);

static int	pbzx_read_bytes(struct archive_read_filter *,
		    unsigned char *, size_t);

static const struct archive_read_filter_bidder_vtable
pbzx_bidder_vtable = {
	.bid = pbzx_bidder_bid,
	.init = pbzx_bidder_init,
};

int
archive_read_support_filter_pbzx(struct archive *_a)
{
	struct archive_read *a = (struct archive_read *)_a;

	if (__archive_read_register_bidder(a, NULL,
	    &pbzx_bidder_vtable) != ARCHIVE_OK)
		return (ARCHIVE_FATAL);
#if HAVE_LZMA_H && HAVE_LIBLZMA
	return (ARCHIVE_OK);
#else
	archive_set_error(_a, ARCHIVE_ERRNO_MISC,
	    "Compressed PBZX chunks require liblzma");
	return (ARCHIVE_WARN);
#endif
}

static int
pbzx_bidder_bid(struct archive_read_filter_bidder *b,
    struct archive_read_filter *f)
{
	const unsigned char *p;
	uint64_t block_size;

	(void)b; /* UNUSED */

	/* Avoid claiming tar members whose names start with "pbzx". */
	p = __archive_read_filter_ahead(f, PBZX_MAGIC_LEN + 8, NULL);
	if (p == NULL || memcmp(p, PBZX_MAGIC, PBZX_MAGIC_LEN) != 0)
		return (0);
	block_size = archive_be64dec(p + PBZX_MAGIC_LEN);
	if (block_size == 0 || block_size > PBZX_MAX_BLOCK)
		return (0);
	/* Four magic bytes and four leading zero size bytes. */
	return (64);
}

static const struct archive_read_filter_vtable
pbzx_reader_vtable = {
	.read = pbzx_filter_read,
	.close = pbzx_filter_close,
};

static int
pbzx_bidder_init(struct archive_read_filter *f)
{
	struct pbzx *pbzx;

	f->code = ARCHIVE_FILTER_PBZX;
	f->name = "pbzx";

	pbzx = calloc(1, sizeof(*pbzx));
	if (pbzx == NULL) {
		archive_set_error(&f->archive->archive, ENOMEM,
		    "Can't allocate pbzx filter data");
		return (ARCHIVE_FATAL);
	}
	f->data = pbzx;
	f->vtable = &pbzx_reader_vtable;

	return (ARCHIVE_OK);
}

static int
pbzx_read_bytes(struct archive_read_filter *f, unsigned char *out,
    size_t len)
{
	size_t remaining = len;
	while (remaining > 0) {
		ssize_t avail;
		const unsigned char *b = __archive_read_filter_ahead(
		    f->upstream, 1, &avail);
		if (b == NULL) {
			if (avail < 0)
				return (ARCHIVE_FATAL);
			archive_set_error(&f->archive->archive,
			    ARCHIVE_ERRNO_FILE_FORMAT,
			    "Truncated pbzx stream");
			return (ARCHIVE_FATAL);
		}
		if ((size_t)avail > remaining)
			avail = (ssize_t)remaining;
		memcpy(out, b, (size_t)avail);
		if (__archive_read_filter_consume(f->upstream, avail) != avail)
			return (ARCHIVE_FATAL);
		out += (size_t)avail;
		remaining -= (size_t)avail;
	}
	return (ARCHIVE_OK);
}

static int
pbzx_error(struct archive_read_filter *f, const char *message)
{
	archive_set_error(&f->archive->archive, ARCHIVE_ERRNO_FILE_FORMAT,
	    "%s", message);
	return (ARCHIVE_FATAL);
}

static ssize_t
pbzx_filter_read(struct archive_read_filter *f, const void **buff)
{
	static const unsigned char xz_magic[] = {
		0xfd, '7', 'z', 'X', 'Z', 0
	};
	struct pbzx *pbzx = f->data;
	unsigned char header[16];
	uint64_t declared, stored;
	ssize_t avail;
	int compressed;

	*buff = NULL;
	if (!pbzx->started) {
		if (pbzx_read_bytes(f, header, PBZX_MAGIC_LEN + 8) != ARCHIVE_OK)
			return (ARCHIVE_FATAL);
		pbzx->block_size = archive_be64dec(header + PBZX_MAGIC_LEN);
		if (memcmp(header, PBZX_MAGIC, PBZX_MAGIC_LEN) != 0 ||
		    pbzx->block_size == 0 || pbzx->block_size > PBZX_MAX_BLOCK)
			return (pbzx_error(f, "Invalid pbzx header"));
		pbzx->started = 1;
	}

	if (__archive_read_filter_ahead(f->upstream, 1, &avail) == NULL) {
		if (avail < 0)
			return (ARCHIVE_FATAL);
		if (!pbzx->have_chunk)
			return (pbzx_error(f, "Missing pbzx chunk"));
		return (0);
	}
	if (pbzx->legacy_final)
		return (pbzx_error(f, "Data after final legacy pbzx chunk"));
	if (pbzx_read_bytes(f, header, sizeof(header)) != ARCHIVE_OK)
		return (ARCHIVE_FATAL);
	declared = archive_be64dec(header);
	stored = archive_be64dec(header + 8);
	if (declared > pbzx->block_size || stored == 0 ||
	    stored > pbzx->block_size + PBZX_STORED_OVERHEAD)
		return (pbzx_error(f, "Invalid pbzx chunk size"));

	/*
	 * Legacy XIP streams use bit 24 as a continuation flag and
	 * zero for the final chunk. Full intermediate chunks have
	 * the same representation as modern 16 MiB blocks.
	 */
	if (declared == 0) {
		if (pbzx->block_size != PBZX_MAX_BLOCK)
			return (pbzx_error(f, "Invalid legacy pbzx flags"));
		pbzx->legacy_final = 1;
	}

	/* Read and validate each chunk before returning its data. */
	if (pbzx->stored == NULL)
		pbzx->stored = malloc((size_t)pbzx->block_size +
		    PBZX_STORED_OVERHEAD);
	if (pbzx->stored == NULL) {
		archive_set_error(&f->archive->archive, ENOMEM,
		    "Can't allocate pbzx input buffer");
		return (ARCHIVE_FATAL);
	}
	if (pbzx_read_bytes(f, pbzx->stored, (size_t)stored) != ARCHIVE_OK)
		return (ARCHIVE_FATAL);

	/*
	 * Modern chunks are stored verbatim when their sizes match.
	 * The legacy final chunk has no uncompressed length, so use
	 * the XZ signature in that case.
	 */
	compressed = declared == 0 ?
	    (stored >= sizeof(xz_magic) &&
	    memcmp(pbzx->stored, xz_magic, sizeof(xz_magic)) == 0) :
	    stored != declared;
	if (!compressed) {
		if (stored > pbzx->block_size)
			return (pbzx_error(f, "Oversized raw pbzx chunk"));
		*buff = pbzx->stored;
		pbzx->have_chunk = 1;
		return ((ssize_t)stored);
	}

	if (stored < sizeof(xz_magic) ||
	    memcmp(pbzx->stored, xz_magic, sizeof(xz_magic)) != 0)
		return (pbzx_error(f, "Invalid pbzx XZ chunk"));
#if HAVE_LZMA_H && HAVE_LIBLZMA
	{
		uint64_t limit = PBZX_DECODER_LIMIT;
		size_t in_pos = 0, out_pos = 0;
		size_t out_size = declared == 0 ?
		    (size_t)pbzx->block_size : (size_t)declared;
		lzma_ret ret;

		if (pbzx->decoded == NULL)
			pbzx->decoded = malloc((size_t)pbzx->block_size);
		if (pbzx->decoded == NULL) {
			archive_set_error(&f->archive->archive, ENOMEM,
			    "Can't allocate pbzx output buffer");
			return (ARCHIVE_FATAL);
		}
		ret = lzma_stream_buffer_decode(&limit, 0, NULL,
		    pbzx->stored, &in_pos, (size_t)stored, pbzx->decoded,
		    &out_pos, out_size);
		if (ret != LZMA_OK || in_pos != stored || out_pos == 0 ||
		    (declared != 0 && out_pos != declared))
			return (pbzx_error(f, "Invalid pbzx XZ size or stream"));
		*buff = pbzx->decoded;
		pbzx->have_chunk = 1;
		return ((ssize_t)out_pos);
	}
#else
	return (pbzx_error(f, "Compressed PBZX chunks require liblzma"));
#endif
}

static int
pbzx_filter_close(struct archive_read_filter *f)
{
	struct pbzx *pbzx = f->data;

	free(pbzx->stored);
	free(pbzx->decoded);
	free(pbzx);
	return (ARCHIVE_OK);
}
