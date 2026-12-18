// SPDX-License-Identifier: GPL-2.0-only
/*
 * ATI/Nintendo Hollywood/Latte AES Engine
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 *
 * Based on code from NPLL:
 * Copyright (C) 2026 Techflash
 */

#include <crypto/aes.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>
#include <crypto/utils.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/unaligned.h>
#include <linux/scatterlist.h>
#include <linux/of.h>
#include "hollywood.h"

#define AES_CTRL  0x00
#define AES_SRC   0x04
#define AES_DEST  0x08
#define AES_KEY   0x0c
#define AES_IV    0x10

#define HLWD_AES_DMA_ALIGN 64

/*
 * Each half of the bounce buffer (input and output). A cbc(aes) request
 * bounces only when its buffers aren't 64-byte aligned. Aligned requests
 * like dm-crypt sectors go straight to the engine in pieces of up to
 * HLWD_CRYPTO_CHUNK. At 4 KiB both halves and the caller's data stay
 * in the 32 KiB L1 data cache.
 */
#define HLWD_AES_BOUNCE SZ_4K

#define AES_CTRL_EXEC BIT(31)
#define AES_CTRL_IRQ  BIT(30)
#define AES_CTRL_ENA  BIT(28)
#define AES_CTRL_DEC  BIT(27)
#define AES_CTRL_CHAIN BIT(12)	/* keep the IV from the previous command */

static struct hlwd_crypto *aes_device;
static DEFINE_MUTEX(aes_device_lock);

/*
 * Bit 0 is set while a request owns the engine and the bounce buffer. The
 * cbc(aes) queue waits for it. ccm(aes) may run in softirq context so it
 * only tries once and does all of its work on the CPU when it can't have
 * the engine.
 */
static unsigned long hlwd_aes_busy;

struct hlwd_aes_ctx {
	struct crypto_skcipher *fallback;
	u8 key[AES_KEYSIZE_128];
	bool use_fallback;
};

struct hlwd_aes_req {
	bool decrypt;
	/* a fallback request has a variable-sized context */
	struct skcipher_request fallback;
};

static int hlwd_aes_setkey(struct crypto_skcipher *tfm, const u8 *key,
			    unsigned int len)
{
	struct hlwd_aes_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	if (len != AES_KEYSIZE_128 && len != AES_KEYSIZE_192 && len != AES_KEYSIZE_256)
		return -EINVAL;

	crypto_skcipher_clear_flags(ctx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_skcipher_set_flags(ctx->fallback, crypto_skcipher_get_flags(tfm) &
				 CRYPTO_TFM_REQ_MASK);
	ret = crypto_skcipher_setkey(ctx->fallback, key, len);
	if (ret)
		return ret;

	ctx->use_fallback = len != AES_KEYSIZE_128;
	memzero_explicit(ctx->key, sizeof(ctx->key));
	if (!ctx->use_fallback)
		memcpy(ctx->key, key, sizeof(ctx->key));

	return 0;
}

static int hlwd_aes_crypt(struct skcipher_request *req, bool decrypt)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct hlwd_aes_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct hlwd_aes_req *rctx = skcipher_request_ctx(req);

	if (req->cryptlen % AES_BLOCK_SIZE)
		return -EINVAL;
	if (!req->cryptlen)
		return 0;
	if (ctx->use_fallback) {
		skcipher_request_set_tfm(&rctx->fallback, ctx->fallback);
		skcipher_request_set_callback(&rctx->fallback, req->base.flags,
					      req->base.complete, req->base.data);
		skcipher_request_set_crypt(&rctx->fallback, req->src, req->dst,
					   req->cryptlen, req->iv);
		return decrypt ? crypto_skcipher_decrypt(&rctx->fallback) :
				 crypto_skcipher_encrypt(&rctx->fallback);
	}

	rctx->decrypt = decrypt;
	return crypto_transfer_skcipher_request_to_engine(aes_device->engine, req);
}

static int hlwd_aes_encrypt(struct skcipher_request *req)
{
	return hlwd_aes_crypt(req, false);
}

static int hlwd_aes_decrypt(struct skcipher_request *req)
{
	return hlwd_aes_crypt(req, true);
}

static void hlwd_aes_load(struct hlwd_crypto *h, const u8 *key, const u8 *iv)
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		hlwd_crypto_write(h, AES_KEY, ((const u32 *)key)[i]);
		hlwd_crypto_write(h, AES_IV, ((const u32 *)iv)[i]);
	}
}

static void hlwd_aes_clear(struct hlwd_crypto *h)
{
	unsigned int i;

	/* Clear the key/IV shift registers after each request */
	for (i = 0; i < 4; i++) {
		hlwd_crypto_write(h, AES_KEY, 0);
		hlwd_crypto_write(h, AES_IV, 0);
	}
}

/*
 * The engine's DMA reuses the last 32-byte line it read, without going to
 * memory, when the next command starts in that line. IOS and MINI clear
 * it with a memory controller flush before each command. Copying one
 * block from a line no request starts at (the bounce output half) does
 * the same.
 */
static int hlwd_aes_drop_line(struct hlwd_crypto *h)
{
	dma_addr_t line = h->dma + HLWD_AES_BOUNCE;
	u32 ctrl;

	hlwd_crypto_write(h, AES_SRC, lower_32_bits(line));
	hlwd_crypto_write(h, AES_DEST, lower_32_bits(line));
	/* EXEC without ENA: a plain one-block copy, without an interrupt */
	hlwd_crypto_write(h, AES_CTRL, AES_CTRL_EXEC);
	return read_poll_timeout_atomic(in_be32, ctrl, !(ctrl & AES_CTRL_EXEC),
					0, 100, false, h->regs + AES_CTRL);
}

static int hlwd_aes_exec(struct hlwd_crypto *h, struct hlwd_aes_ctx *ctx,
			 bool decrypt, const u8 *iv, dma_addr_t src,
			 dma_addr_t dst, unsigned int len)
{
	int ret;

	ret = hlwd_aes_drop_line(h);
	if (ret)
		return ret;

	hlwd_aes_load(h, ctx->key, iv);
	hlwd_crypto_write(h, AES_SRC, lower_32_bits(src));
	hlwd_crypto_write(h, AES_DEST, lower_32_bits(dst));
	return hlwd_crypto_run(h, AES_CTRL_EXEC | AES_CTRL_ENA | AES_CTRL_IRQ |
			       (decrypt ? AES_CTRL_DEC : 0) |
			       (len / AES_BLOCK_SIZE - 1));
}

/* Fallback (slow): stage everything through the bounce buffer */
static int hlwd_aes_do_bounce(struct skcipher_request *req,
			      struct hlwd_aes_ctx *ctx, bool decrypt, u8 *iv)
{
	struct hlwd_crypto *h = aes_device;
	u8 next_iv[AES_BLOCK_SIZE];
	unsigned int off = 0, len;
	int ret = 0;

	while (off < req->cryptlen) {
		len = min_t(unsigned int, req->cryptlen - off, HLWD_AES_BOUNCE);
		scatterwalk_map_and_copy(h->buf, req->src, off, len, 0);
		if (decrypt)
			memcpy(next_iv, h->buf + len - AES_BLOCK_SIZE, sizeof(next_iv));

		hlwd_crypto_buf_to_dev(h, 0, len);
		hlwd_crypto_buf_for_dev(h, HLWD_AES_BOUNCE, len);
		ret = hlwd_aes_exec(h, ctx, decrypt, iv, h->dma,
				    h->dma + HLWD_AES_BOUNCE, len);
		if (ret)
			break;
		hlwd_crypto_buf_to_cpu(h, HLWD_AES_BOUNCE, len);

		if (!decrypt)
			memcpy(next_iv, h->buf + HLWD_AES_BOUNCE + len - AES_BLOCK_SIZE,
			       sizeof(next_iv));

		scatterwalk_map_and_copy(h->buf + HLWD_AES_BOUNCE, req->dst, off, len, 1);
		memcpy(iv, next_iv, AES_BLOCK_SIZE);
		off += len;
	}

	len = min_t(unsigned int, req->cryptlen, HLWD_AES_BOUNCE);
	memzero_explicit(h->buf, len);
	memzero_explicit(h->buf + HLWD_AES_BOUNCE, len);
	/* write the zeros back, so the data does not stay in RAM */
	hlwd_crypto_buf_to_dev(h, 0, len);
	hlwd_crypto_buf_to_dev(h, HLWD_AES_BOUNCE, len);
	return ret;
}

/*
 * When the request's buffers satisfy the engine's alignment rules we can map
 * them directly and avoid the bounce copies (slow)
 */
static bool hlwd_aes_sg_direct(struct scatterlist *sg, unsigned int remaining)
{
	unsigned int len;

	while (remaining) {
		if (!sg)
			return false;

		len = min(sg->length, remaining);
		if (!IS_ALIGNED(sg_phys(sg), HLWD_AES_DMA_ALIGN) ||
		    !IS_ALIGNED(len, HLWD_AES_DMA_ALIGN))
			return false;

		remaining -= len;
		sg = sg_next(sg);
	}
	return true;
}

static dma_addr_t hlwd_aes_map(struct device *dev, struct scatterlist *sg,
			       unsigned int off, unsigned int len,
			       enum dma_data_direction dir)
{
	phys_addr_t phys = sg_phys(sg) + off;

	/* An entry may span several contiguous pages, so don't trust sg->offset */
	return dma_map_page(dev, pfn_to_page(PHYS_PFN(phys)), offset_in_page(phys),
			    len, dir);
}

static int hlwd_aes_do_direct(struct skcipher_request *req,
			      struct hlwd_aes_ctx *ctx, bool decrypt, u8 *iv)
{
	struct hlwd_crypto *h = aes_device;
	struct device *dev = h->dev;
	struct scatterlist *ssg = req->src, *dsg = req->dst;
	bool inplace = req->src == req->dst;
	unsigned int soff = 0, doff = 0, done = 0, len;
	u8 next_iv[AES_BLOCK_SIZE];
	dma_addr_t sdma, ddma;
	int ret = 0;

	while (done < req->cryptlen) {
		len = min3(ssg->length - soff, dsg->length - doff,
			   (unsigned int)HLWD_CRYPTO_CHUNK);
		len = min(len, req->cryptlen - done);

		/* Decrypting in place clobbers the next IV, so take it first */
		if (decrypt)
			scatterwalk_map_and_copy(next_iv, req->src,
						 done + len - AES_BLOCK_SIZE,
						 AES_BLOCK_SIZE, 0);

		sdma = hlwd_aes_map(dev, ssg, soff, len,
				    inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);
		if (dma_mapping_error(dev, sdma)) {
			ret = -EIO;
			break;
		}
		ddma = sdma;
		if (!inplace) {
			ddma = hlwd_aes_map(dev, dsg, doff, len, DMA_FROM_DEVICE);
			if (dma_mapping_error(dev, ddma)) {
				dma_unmap_page(dev, sdma, len, DMA_TO_DEVICE);
				ret = -EIO;
				break;
			}
		}

		ret = hlwd_aes_exec(h, ctx, decrypt, iv, sdma, ddma, len);

		if (!inplace)
			dma_unmap_page(dev, ddma, len, DMA_FROM_DEVICE);
		dma_unmap_page(dev, sdma, len,
			       inplace ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE);
		if (ret)
			break;

		if (!decrypt)
			scatterwalk_map_and_copy(next_iv, req->dst,
						 done + len - AES_BLOCK_SIZE,
						 AES_BLOCK_SIZE, 0);
		memcpy(iv, next_iv, AES_BLOCK_SIZE);

		done += len;
		soff += len;
		doff += len;
		if (soff >= ssg->length) {
			ssg = sg_next(ssg);
			soff = 0;
		}
		if (doff >= dsg->length) {
			dsg = sg_next(dsg);
			doff = 0;
		}
	}
	return ret;
}

static int hlwd_aes_do_one(struct crypto_engine *engine, void *areq)
{
	struct skcipher_request *req = container_of(areq, struct skcipher_request, base);
	struct hlwd_aes_ctx *ctx = crypto_skcipher_ctx(crypto_skcipher_reqtfm(req));
	struct hlwd_aes_req *rctx = skcipher_request_ctx(req);
	struct hlwd_crypto *h = aes_device;
	u8 iv[AES_BLOCK_SIZE];
	int ret;

	while (test_and_set_bit_lock(0, &hlwd_aes_busy))
		usleep_range(10, 50);

	memcpy(iv, req->iv, sizeof(iv));
	if (hlwd_aes_sg_direct(req->src, req->cryptlen) &&
	    hlwd_aes_sg_direct(req->dst, req->cryptlen))
		ret = hlwd_aes_do_direct(req, ctx, rctx->decrypt, iv);
	else
		ret = hlwd_aes_do_bounce(req, ctx, rctx->decrypt, iv);
	if (!ret)
		memcpy(req->iv, iv, sizeof(iv));

	hlwd_aes_clear(h);
	clear_bit_unlock(0, &hlwd_aes_busy);
	crypto_finalize_skcipher_request(engine, req, ret);
	return 0;
}

static int hlwd_aes_init_tfm(struct crypto_skcipher *tfm)
{
	struct hlwd_aes_ctx *ctx = crypto_skcipher_ctx(tfm);

	ctx->fallback = crypto_alloc_skcipher("cbc(aes)", 0,
					    CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);

	crypto_skcipher_set_reqsize(tfm, sizeof(struct hlwd_aes_req) +
				   crypto_skcipher_reqsize(ctx->fallback));
	return 0;
}

static void hlwd_aes_exit_tfm(struct crypto_skcipher *tfm)
{
	struct hlwd_aes_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_free_skcipher(ctx->fallback);
	memzero_explicit(ctx->key, sizeof(ctx->key));
}

static struct skcipher_engine_alg hlwd_aes_alg = {
	.base = {
		.base = {
			.cra_name = "cbc(aes)",
			.cra_driver_name = "cbc-aes-hollywood",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = AES_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct hlwd_aes_ctx),
			.cra_module = THIS_MODULE,
		},
		.min_keysize = AES_MIN_KEY_SIZE,
		.max_keysize = AES_MAX_KEY_SIZE,
		.ivsize = AES_BLOCK_SIZE,
		.setkey = hlwd_aes_setkey,
		.encrypt = hlwd_aes_encrypt,
		.decrypt = hlwd_aes_decrypt,
		.init = hlwd_aes_init_tfm,
		.exit = hlwd_aes_exit_tfm,
	},
	.op.do_one_request = hlwd_aes_do_one,
};

/*
 * ccm(aes) for Wi-Fi's WPA2 (CCMP). mac80211 only takes synchronous
 * algorithms and calls them in softirq context. That rules out the queued
 * cbc(aes) above. Here the CPU does the CTR half while the polled engine
 * does the CBC-MAC half at the same time.
 *
 * Encrypting puts the plaintext in the bounce buffer first. The engine
 * works through it during the CTR pass. Decrypting runs the CTR pass
 * HCCM_PIECE bytes at a time. The engine takes each piece of plaintext
 * while the CPU makes the next.
 *
 * A request's later commands keep the engine's IV (the running MAC) from
 * the command before. Only the first one loads the key and IV. The MAC is
 * read back once at the end. Short messages, 192-bit and 256-bit keys, and
 * requests that find the engine busy or disabled do the MAC on the CPU as
 * well.
 *
 * The CPU's AES uses 4 tables of 1 KiB. The counter blocks of a request
 * differ only in their last byte until it wraps. So CTR works out most of
 * the first 2 rounds once per 256 blocks. Round 1 then needs 1 lookup and
 * round 2 needs 4. The tables are loaded into the data cache at the start
 * of each request and again every HCCM_RELOAD blocks. A lookup then takes
 * the same time whatever its index unless something like an interrupt
 * evicts a line in between. The AES library loads its table for the same
 * reason.
 */
#define HCCM_HW_MIN	128	/* MAC input below this many bytes runs all on the CPU */
#define HCCM_PIECE	1024	/* bytes of CTR between engine commands when decrypting */
#define HCCM_RELOAD	16	/* blocks between loads of the tables */
#define HCCM_LINE	32	/* the engine's DMA line (see hlwd_aes_drop_line()) */
#define HCCM_MARK	0x6863636d6d61726bULL	/* see hccm_hw_result() */

struct hccm_ctx {
	u32 rk[AES_MAX_KEYLENGTH_U32];	/* round keys as big-endian words */
	unsigned int rounds;
	bool hw;			/* a key the engine takes (128 bits) */
};

struct hccm_req {
	const struct hccm_ctx *ctx;
	struct hlwd_crypto *h;		/* the engine if this request has it */
	unsigned int reload;		/* blocks until the tables are loaded again */
	int err;			/* error from the engine */

	/* CTR counter block and rounds 1 and 2 without byte 15 */
	u32 c[4];
	u32 k0, d[4];

	/* CBC-MAC */
	u8 mac[AES_BLOCK_SIZE];
	unsigned int off;	/* bytes in mac's partial block (CPU) or in the buffer (engine) */
	unsigned int sent;	/* bytes the engine has done or is doing */
	unsigned int end;	/* end of the engine's last command */
	bool started, running;
};

static u32 hccm_te[4][256] __aligned(L1_CACHE_BYTES);

/*
 * Reach each table through a pointer the compiler can't relate to the
 * others. Otherwise GCC reaches 3 of them as offsets from the first and
 * spends an add on each lookup. An indexed load needs none.
 */
#define HCCM_TABLES						\
	const u32 *T0 = hccm_te[0], *T1 = hccm_te[1];		\
	const u32 *T2 = hccm_te[2], *T3 = hccm_te[3];		\
	OPTIMIZER_HIDE_VAR(T0);					\
	OPTIMIZER_HIDE_VAR(T1);					\
	OPTIMIZER_HIDE_VAR(T2);					\
	OPTIMIZER_HIDE_VAR(T3)

#define HCCM_ROUND(a, b, c, d, k)				\
	(T0[(a) >> 24] ^ T1[((b) >> 16) & 0xff] ^		\
	 T2[((c) >> 8) & 0xff] ^ T3[(d) & 0xff] ^ (k))

/* The last round has no MixColumns so take each S-box byte from a table */
#define HCCM_LAST(a, b, c, d, k)				\
	((T2[(a) >> 24] & 0xff000000) ^			\
	 (T3[((b) >> 16) & 0xff] & 0x00ff0000) ^		\
	 (T0[((c) >> 8) & 0xff] & 0x0000ff00) ^			\
	 (T1[(d) & 0xff] & 0x000000ff) ^ (k))

static void hccm_init_tables(void)
{
	unsigned int i, k;

	for (i = 0; i < 256; i++) {
		u32 s = crypto_aes_sbox[i];
		u32 s2 = (s << 1) ^ (s & 0x80 ? 0x11b : 0);

		/* SubBytes and MixColumns for a byte in row 0 (2s, s, s, 3s) */
		hccm_te[0][i] = s2 << 24 | s << 16 | s << 8 | (s2 ^ s);
		for (k = 1; k < 4; k++)
			hccm_te[k][i] = ror32(hccm_te[0][i], 8 * k);
	}
}

static void hccm_load_tables(void)
{
	const u8 *p = (const u8 *)hccm_te;
	unsigned int i;

	for (i = 0; i < sizeof(hccm_te); i += L1_CACHE_BYTES)
		(void)READ_ONCE(p[i]);
}

static void hccm_tick(struct hccm_req *r)
{
	if (!--r->reload) {
		hccm_load_tables();
		r->reload = HCCM_RELOAD;
	}
}

/*
 * Rounds @from to @rounds - 1 and then the last round. The state passed in
 * is the one after round @from - 1.
 */
static __always_inline void hccm_rounds(const u32 *rk, unsigned int rounds, unsigned int from,
					u32 s0, u32 s1, u32 s2, u32 s3, u32 out[4])
{
	HCCM_TABLES;
	unsigned int i;

	for (i = from; i < rounds; i++) {
		u32 t0 = HCCM_ROUND(s0, s1, s2, s3, rk[4 * i]);
		u32 t1 = HCCM_ROUND(s1, s2, s3, s0, rk[4 * i + 1]);
		u32 t2 = HCCM_ROUND(s2, s3, s0, s1, rk[4 * i + 2]);
		u32 t3 = HCCM_ROUND(s3, s0, s1, s2, rk[4 * i + 3]);

		s0 = t0;
		s1 = t1;
		s2 = t2;
		s3 = t3;
	}
	rk += 4 * rounds;
	out[0] = HCCM_LAST(s0, s1, s2, s3, rk[0]);
	out[1] = HCCM_LAST(s1, s2, s3, s0, rk[1]);
	out[2] = HCCM_LAST(s2, s3, s0, s1, rk[2]);
	out[3] = HCCM_LAST(s3, s0, s1, s2, rk[3]);
}

/* One block on the CPU (out and in may be the same buffer) */
static void hccm_block(struct hccm_req *r, u8 *out, const u8 *in)
{
	const u32 *rk = r->ctx->rk;
	u32 o[4];

	hccm_tick(r);
	hccm_rounds(rk, r->ctx->rounds, 1,
		    get_unaligned_be32(in) ^ rk[0], get_unaligned_be32(in + 4) ^ rk[1],
		    get_unaligned_be32(in + 8) ^ rk[2], get_unaligned_be32(in + 12) ^ rk[3],
		    o);
	put_unaligned_be32(o[0], out);
	put_unaligned_be32(o[1], out + 4);
	put_unaligned_be32(o[2], out + 8);
	put_unaligned_be32(o[3], out + 12);
}

/*
 * Work out round 1 without its byte 15 lookup (only column 0 has one) and
 * round 2 without its 4 lookups of round 1's column 0.
 */
static void hccm_ctr_prepare(struct hccm_req *r)
{
	HCCM_TABLES;
	const u32 *rk = r->ctx->rk;
	u32 s0 = r->c[0] ^ rk[0], s1 = r->c[1] ^ rk[1];
	u32 s2 = r->c[2] ^ rk[2], s3 = r->c[3] ^ rk[3];
	u32 t1 = HCCM_ROUND(s1, s2, s3, s0, rk[5]);
	u32 t2 = HCCM_ROUND(s2, s3, s0, s1, rk[6]);
	u32 t3 = HCCM_ROUND(s3, s0, s1, s2, rk[7]);

	r->k0 = T0[s0 >> 24] ^ T1[(s1 >> 16) & 0xff] ^ T2[(s2 >> 8) & 0xff] ^ rk[4];
	r->d[0] = T1[(t1 >> 16) & 0xff] ^ T2[(t2 >> 8) & 0xff] ^ T3[t3 & 0xff] ^ rk[8];
	r->d[1] = T0[t1 >> 24] ^ T1[(t2 >> 16) & 0xff] ^ T2[(t3 >> 8) & 0xff] ^ rk[9];
	r->d[2] = T0[t2 >> 24] ^ T1[(t3 >> 16) & 0xff] ^ T3[t1 & 0xff] ^ rk[10];
	r->d[3] = T0[t3 >> 24] ^ T2[(t1 >> 8) & 0xff] ^ T3[t2 & 0xff] ^ rk[11];
}

static void hccm_ctr(struct hccm_req *r, u8 *dst, const u8 *src, unsigned int len)
{
	HCCM_TABLES;
	const u32 *rk = r->ctx->rk;
	unsigned int n, i;
	u32 t0, o[4];

	for (; len; len -= n, src += n, dst += n) {
		n = min(len, AES_BLOCK_SIZE);
		hccm_tick(r);
		t0 = r->k0 ^ T3[(r->c[3] ^ rk[3]) & 0xff];
		hccm_rounds(rk, r->ctx->rounds, 3,
			    r->d[0] ^ T0[t0 >> 24], r->d[1] ^ T3[t0 & 0xff],
			    r->d[2] ^ T2[(t0 >> 8) & 0xff], r->d[3] ^ T1[(t0 >> 16) & 0xff],
			    o);
		if (n == AES_BLOCK_SIZE) {
			put_unaligned_be32(get_unaligned_be32(src) ^ o[0], dst);
			put_unaligned_be32(get_unaligned_be32(src + 4) ^ o[1], dst + 4);
			put_unaligned_be32(get_unaligned_be32(src + 8) ^ o[2], dst + 8);
			put_unaligned_be32(get_unaligned_be32(src + 12) ^ o[3], dst + 12);
		} else {
			for (i = 0; i < n; i++)
				dst[i] = src[i] ^ (o[i / 4] >> (24 - 8 * (i % 4)));
		}
		/* Next counter block. Redo rounds 1 and 2 when byte 15 wraps. */
		if (!(++r->c[3] & 0xff)) {
			if (!r->c[3] && !++r->c[2] && !++r->c[1])
				r->c[0]++;
			hccm_ctr_prepare(r);
		}
	}
}

/* Start a CBC-encrypt command over buffer bytes [sent, end) */
static void hccm_hw_start(struct hccm_req *r, unsigned int end)
{
	struct hlwd_crypto *h = r->h;
	unsigned int out = HLWD_AES_BOUNCE + end - AES_BLOCK_SIZE, i;
	u32 ctrl = AES_CTRL_EXEC | AES_CTRL_ENA | ((end - r->sent) / AES_BLOCK_SIZE - 1);
	u64 *mark = (u64 *)(h->buf + out);

	if (r->err)
		return;
	hlwd_crypto_buf_to_dev(h, r->sent, end - r->sent);
	mark[0] = HCCM_MARK;
	mark[1] = HCCM_MARK;
	hlwd_crypto_buf_to_dev(h, out, AES_BLOCK_SIZE);
	if (!r->started) {
		/*
		 * The first command starts in the buffer's first line. The
		 * engine may still hold that line from the last request.
		 */
		r->err = hlwd_aes_drop_line(h);
		if (r->err)
			return;
		for (i = 0; i < 4; i++) {
			hlwd_crypto_write(h, AES_KEY, r->ctx->rk[i]);
			hlwd_crypto_write(h, AES_IV, 0);
		}
		r->started = true;
	} else {
		ctrl |= AES_CTRL_CHAIN;
	}
	hlwd_crypto_write(h, AES_SRC, lower_32_bits(h->dma + r->sent));
	hlwd_crypto_write(h, AES_DEST, lower_32_bits(h->dma + HLWD_AES_BOUNCE + r->sent));
	hlwd_crypto_write(h, AES_CTRL, ctrl);
	r->end = end;
	r->running = true;
}

/* Wait for the engine's command. With nowait only check whether it's done. */
static bool hccm_hw_wait(struct hccm_req *r, bool nowait)
{
	struct hlwd_crypto *h = r->h;
	u32 ctrl;

	if (!r->running)
		return true;
	ctrl = in_be32(h->regs + AES_CTRL);
	if (ctrl & AES_CTRL_EXEC) {
		if (nowait)
			return false;
		r->err = read_poll_timeout_atomic(in_be32, ctrl, !(ctrl & AES_CTRL_EXEC),
						  0, 1000, false, h->regs + AES_CTRL);
	}
	if (ctrl & HLWD_CRYPTO_CTRL_ERR)
		r->err = -EIO;
	r->sent = r->end;
	r->running = false;
	return true;
}

static bool hccm_hw_landed(struct hlwd_crypto *h, unsigned int out)
{
	const u64 *p = (const u64 *)(h->buf + out);

	hlwd_crypto_buf_to_cpu(h, out, AES_BLOCK_SIZE);
	return READ_ONCE(p[0]) != HCCM_MARK && READ_ONCE(p[1]) != HCCM_MARK;
}

/*
 * The last command's last output block is the MAC so far. The engine
 * clears EXEC before that block reaches memory. IOS and MINI flush the
 * engine's path to memory after each command. Here the block is read only
 * once it has replaced the mark.
 */
static void hccm_hw_result(struct hccm_req *r)
{
	struct hlwd_crypto *h = r->h;
	unsigned int out = HLWD_AES_BOUNCE + r->end - AES_BLOCK_SIZE;
	bool landed;

	if (read_poll_timeout_atomic(hccm_hw_landed, landed, landed, 0, 1000, false, h, out))
		r->err = -ETIMEDOUT;
	memcpy(r->mac, h->buf + out, AES_BLOCK_SIZE);
}

static void hccm_mac(struct hccm_req *r, const u8 *p, unsigned int len)
{
	struct hlwd_crypto *h = r->h;
	unsigned int n;

	if (!h) {
		if (r->off) {
			n = min(len, AES_BLOCK_SIZE - r->off);
			crypto_xor(r->mac + r->off, p, n);
			r->off += n;
			p += n;
			len -= n;
			if (r->off < AES_BLOCK_SIZE)
				return;
			hccm_block(r, r->mac, r->mac);
		}
		for (; len >= AES_BLOCK_SIZE; len -= AES_BLOCK_SIZE, p += AES_BLOCK_SIZE) {
			crypto_xor(r->mac, p, AES_BLOCK_SIZE);
			hccm_block(r, r->mac, r->mac);
		}
		crypto_xor(r->mac, p, len);
		r->off = len;
		return;
	}
	while (len) {
		if (r->off == HLWD_AES_BOUNCE) {
			/*
			 * The buffer is full. Let the engine finish it all
			 * and then start over.
			 */
			hccm_hw_wait(r, false);
			if (r->sent < r->off) {
				hccm_hw_start(r, r->off);
				hccm_hw_wait(r, false);
			}
			r->off = 0;
			r->sent = 0;
		}
		n = min(len, HLWD_AES_BOUNCE - r->off);
		memcpy(h->buf + r->off, p, n);
		r->off += n;
		p += n;
		len -= n;
	}
}

/* Zero-pad the MAC input to a whole block */
static void hccm_mac_pad(struct hccm_req *r)
{
	unsigned int n = r->off % AES_BLOCK_SIZE;

	if (!n)
		return;
	if (!r->h) {
		hccm_block(r, r->mac, r->mac);
		r->off = 0;
		return;
	}
	memset(r->h->buf + r->off, 0, AES_BLOCK_SIZE - n);
	r->off += AES_BLOCK_SIZE - n;
}

/*
 * Hand an idle engine the whole lines that are ready. Ending each command
 * on a line keeps the next one out of the line the engine holds.
 */
static void hccm_mac_kick(struct hccm_req *r)
{
	unsigned int end = round_down(r->off, HCCM_LINE);

	if (!r->h || !hccm_hw_wait(r, true))
		return;
	if (end >= r->sent + 2 * HCCM_LINE)
		hccm_hw_start(r, end);
}

static void hccm_mac_final(struct hccm_req *r)
{
	struct hlwd_crypto *h = r->h;
	unsigned int left;
	const u8 *p;

	hccm_mac_pad(r);
	if (!h)
		return;
	hccm_hw_wait(r, false);
	left = r->off - r->sent;
	if (!r->started || left > 2 * AES_BLOCK_SIZE) {
		hccm_hw_start(r, r->off);
		hccm_hw_wait(r, false);
		left = 0;
	}
	if (r->err)
		return;
	hccm_hw_result(r);
	/* Up to 2 blocks are cheaper on the CPU than another command */
	for (p = h->buf + r->sent; left; left -= AES_BLOCK_SIZE, p += AES_BLOCK_SIZE) {
		crypto_xor(r->mac, p, AES_BLOCK_SIZE);
		hccm_block(r, r->mac, r->mac);
	}
}

static int hccm_crypt(struct aead_request *req, bool enc)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int l = req->iv[0] + 1, len, macin, i;
	struct hccm_req r = { .ctx = crypto_aead_ctx(tfm), .reload = HCCM_RELOAD };
	struct hlwd_crypto *h = aes_device;
	u8 b0[AES_BLOCK_SIZE], s0[AES_BLOCK_SIZE], tag[AES_BLOCK_SIZE];
	struct skcipher_walk walk;
	int err;

	/* The nonce leaves l bytes for the message length */
	if (l < 2 || l > 8 || (!enc && req->cryptlen < authsize))
		return -EINVAL;
	len = req->cryptlen - (enc ? 0 : authsize);
	if (l < 4 && len >> (8 * l))
		return -EOVERFLOW;

	/* B0 holds the flags, nonce, and message length */
	memcpy(b0, req->iv, AES_BLOCK_SIZE);
	b0[0] |= (req->assoclen ? 0x40 : 0) | (authsize - 2) / 2 << 3;
	memset(b0 + AES_BLOCK_SIZE - l, 0, l);
	for (i = 0; i < min(l, 4U); i++)
		b0[AES_BLOCK_SIZE - 1 - i] = len >> (8 * i);

	/* Counter block A0 encrypts the tag and A1 onward the message */
	memcpy(s0, req->iv, AES_BLOCK_SIZE);
	memset(s0 + AES_BLOCK_SIZE - l, 0, l);
	for (i = 0; i < 4; i++)
		r.c[i] = get_unaligned_be32(s0 + 4 * i);
	r.c[3]++;
	hccm_load_tables();
	hccm_block(&r, s0, s0);

	macin = AES_BLOCK_SIZE + round_up(len, AES_BLOCK_SIZE);
	if (req->assoclen)
		macin += round_up(req->assoclen + (req->assoclen < 0xff00 ? 2 : 6),
				  AES_BLOCK_SIZE);
	if (r.ctx->hw && macin >= HCCM_HW_MIN && h && !h->failed) {
		preempt_disable();
		if (!test_and_set_bit_lock(0, &hlwd_aes_busy))
			r.h = h;
		else
			preempt_enable();
	}

	if (r.h)
		hccm_mac(&r, b0, AES_BLOCK_SIZE);	/* the engine starts from IV 0 */
	else
		hccm_block(&r, r.mac, b0);

	if (req->assoclen) {
		unsigned int left = req->assoclen, n;
		struct scatter_walk sw;
		u8 hdr[6];

		/* The AAD's length and then the AAD padded to a block */
		if (left < 0xff00) {
			put_unaligned_be16(left, hdr);
			n = 2;
		} else {
			put_unaligned_be16(0xfffe, hdr);
			put_unaligned_be32(left, hdr + 2);
			n = 6;
		}
		hccm_mac(&r, hdr, n);
		scatterwalk_start(&sw, req->src);
		for (; left; left -= n) {
			n = scatterwalk_next(&sw, left);
			hccm_mac(&r, sw.addr, n);
			scatterwalk_done_src(&sw, n);
		}
		hccm_mac_pad(&r);
	}

	if (!enc)
		scatterwalk_map_and_copy(tag, req->src, req->assoclen + len, authsize, 0);

	err = enc ? skcipher_walk_aead_encrypt(&walk, req, true) :
		    skcipher_walk_aead_decrypt(&walk, req, true);
	hccm_ctr_prepare(&r);
	while (walk.nbytes) {
		unsigned int n = walk.nbytes, done, piece;
		const u8 *src = walk.src.virt.addr;
		u8 *dst = walk.dst.virt.addr;

		if (n < walk.total)
			n = round_down(n, AES_BLOCK_SIZE);
		for (done = 0; done < n; done += piece) {
			piece = n - done;
			if (enc)
				hccm_mac(&r, src + done, piece);
			else if (r.h)
				piece = min(piece, HCCM_PIECE);
			hccm_mac_kick(&r);
			hccm_ctr(&r, dst + done, src + done, piece);
			if (!enc)
				hccm_mac(&r, dst + done, piece);
		}
		hccm_mac_kick(&r);
		err = skcipher_walk_done(&walk, walk.nbytes - n);
	}
	hccm_mac_final(&r);

	if (r.h) {
		if (r.err) {
			h->failed = true;
			dev_err(h->dev, "ccm(aes) engine error %d; engine disabled\n", r.err);
			err = err ?: r.err;
		}
		hlwd_crypto_write(h, AES_CTRL, 0);
		hlwd_aes_clear(h);
		clear_bit_unlock(0, &hlwd_aes_busy);
		preempt_enable();
	}

	if (!err) {
		crypto_xor(r.mac, s0, AES_BLOCK_SIZE);
		if (enc)
			scatterwalk_map_and_copy(r.mac, req->dst, req->assoclen + len,
						 authsize, 1);
		else if (crypto_memneq(r.mac, tag, authsize))
			err = -EBADMSG;
	}
	memzero_explicit(&r, sizeof(r));
	memzero_explicit(s0, sizeof(s0));
	return err;
}

static int hccm_encrypt(struct aead_request *req)
{
	return hccm_crypt(req, true);
}

static int hccm_decrypt(struct aead_request *req)
{
	return hccm_crypt(req, false);
}

static int hccm_setkey(struct crypto_aead *tfm, const u8 *key, unsigned int len)
{
	struct hccm_ctx *ctx = crypto_aead_ctx(tfm);
	struct crypto_aes_ctx ak;
	unsigned int i;
	int ret;

	ret = aes_expandkey(&ak, key, len);
	if (ret)
		return ret;
	ctx->rounds = 6 + len / 4;
	/* The library's round keys are little-endian words */
	for (i = 0; i < 4 * (ctx->rounds + 1); i++)
		ctx->rk[i] = swab32(ak.key_enc[i]);
	ctx->hw = len == AES_KEYSIZE_128;
	memzero_explicit(&ak, sizeof(ak));
	return 0;
}

static int hccm_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	/* 4, 6, 8, 10, 12, 14, or 16 bytes */
	return authsize < 4 || authsize % 2 ? -EINVAL : 0;
}

static struct aead_alg hccm_alg = {
	.base = {
		.cra_name = "ccm(aes)",
		.cra_driver_name = "ccm-aes-hollywood",
		.cra_priority = 400,
		.cra_flags = CRYPTO_ALG_KERN_DRIVER_ONLY,
		.cra_blocksize = 1,
		.cra_ctxsize = sizeof(struct hccm_ctx),
		.cra_module = THIS_MODULE,
	},
	.setkey = hccm_setkey,
	.setauthsize = hccm_setauthsize,
	.encrypt = hccm_encrypt,
	.decrypt = hccm_decrypt,
	.ivsize = AES_BLOCK_SIZE,
	.maxauthsize = AES_BLOCK_SIZE,
	.chunksize = AES_BLOCK_SIZE,
};

static bool hccm_registered;

static int hlwd_aes_probe(struct platform_device *pdev)
{
	struct hlwd_crypto *h;
	int ret;

	mutex_lock(&aes_device_lock);
	if (aes_device) {
		ret = -EBUSY;
		goto out;
	}

	h = hlwd_crypto_init(pdev, HLWD_AES_BOUNCE * 2);
	if (IS_ERR(h)) {
		ret = PTR_ERR(h);
		goto out;
	}

	aes_device = h;
	ret = crypto_engine_register_skcipher(&hlwd_aes_alg);
	if (ret) {
		aes_device = NULL;
		hlwd_crypto_exit(h);
		goto out;
	}

	hccm_init_tables();
	if (crypto_register_aead(&hccm_alg))
		dev_warn(&pdev->dev, "ccm(aes) not registered\n");
	else
		hccm_registered = true;
out:
	mutex_unlock(&aes_device_lock);
	return ret;
}

static void hlwd_aes_remove(struct platform_device *pdev)
{
	if (hccm_registered)
		crypto_unregister_aead(&hccm_alg);
	hccm_registered = false;
	crypto_engine_unregister_skcipher(&hlwd_aes_alg);
	hlwd_crypto_exit(platform_get_drvdata(pdev));
	aes_device = NULL;
}

static const struct of_device_id hlwd_aes_match[] = {
	{ .compatible = "nintendo,hollywood-aes" },
	{ .compatible = "nintendo,latte-aes" },
	{}
};
MODULE_DEVICE_TABLE(of, hlwd_aes_match);
static struct platform_driver hlwd_aes_driver = {
	.probe = hlwd_aes_probe,
	.remove = hlwd_aes_remove,
	.driver = {
		.name = "hollywood-aes",
		.of_match_table = hlwd_aes_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(hlwd_aes_driver);
MODULE_DESCRIPTION("ATI/Nintendo Hollywood/Latte AES-CBC accelerator");
MODULE_AUTHOR("Michael \"Techflash\" Garofalo");
MODULE_LICENSE("GPL");
MODULE_ALIAS_CRYPTO("cbc(aes)");
MODULE_ALIAS_CRYPTO("ccm(aes)");
