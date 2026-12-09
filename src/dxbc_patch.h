#pragma once

// S6-066 (DECISIONS §64): rewrite one of ACO's per-texel transparency pixel shaders into the per-sample
// permutation the game itself ships for its other particle materials.
//
// ACO renders particles, smoke, cloth and splashes into a half-resolution 4x MSAA target that it then
// de-interleaves into the render-resolution scene (sample (y&1)*2+(x&1) of texel (x>>1, y>>1)). A pixel
// shader that declares its inputs `sample` runs once per sample, i.e. at full render resolution. One that
// does not runs once per texel and the de-interleave spreads that one colour over a 2x2 block of render
// pixels: the blocky smoke (skill B35). The game compiles both permutations - capture1.rdc has material
// 14043 (per-sample) and 14045 (per-texel), whose SHEX differ in exactly two ways:
//   1. every `dcl_input_ps[_siv] linear [noperspective]` carries the `sample` modifier, and
//   2. every `sample` is a `sample_b` with bias PassParams_constants.gradientAdjustMipBias.x (cb1[55].x;
//      -1 in the transparency pass, whose quads span two render pixels; 0 elsewhere).
// patch_to_sample_rate() applies exactly those two edits; on 14045 it reproduces 14043's SHEX token for
// token (tools/dxbc-patch-test). Nothing else in the container changes except its sizes and checksum.
//
// Structured control flow in SM4/5 has no instruction offsets, so growing an instruction is safe.

#include <cstdint>
#include <cstring>
#include <vector>

namespace dlssdx11::dxbc
{
	// The DXBC container checksum (MD5 with DXBC's own final-block layout). Over bytes [20, size).
	inline void checksum(const uint8_t *data, size_t size, uint32_t out[4])
	{
		auto F = [](uint32_t x, uint32_t y, uint32_t z) { return (x & y) | (~x & z); };
		auto G = [](uint32_t x, uint32_t y, uint32_t z) { return (x & z) | (y & ~z); };
		auto H = [](uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; };
		auto I = [](uint32_t x, uint32_t y, uint32_t z) { return y ^ (x | ~z); };
		auto rol = [](uint32_t v, int s) { return (v << s) | (v >> (32 - s)); };
		static const uint32_t K[64] = {
			0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
			0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
			0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
			0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
			0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
			0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
			0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
			0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
		static const int S[64] = {
			7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
			4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
		uint32_t h[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
		auto block = [&](const uint32_t *m) {
			uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
			for (int i = 0; i < 64; ++i)
			{
				uint32_t f; int g;
				if (i < 16)      { f = F(b, c, d); g = i; }
				else if (i < 32) { f = G(b, c, d); g = (5 * i + 1) & 15; }
				else if (i < 48) { f = H(b, c, d); g = (3 * i + 5) & 15; }
				else             { f = I(b, c, d); g = (7 * i) & 15; }
				const uint32_t t = d; d = c; c = b;
				b = b + rol(a + f + K[i] + m[g], S[i]);
				a = t;
			}
			h[0] += a; h[1] += b; h[2] += c; h[3] += d;
		};
		const uint8_t *p = data + 20;
		const size_t len = size - 20;
		const uint32_t bits = static_cast<uint32_t>(len * 8);
		size_t full = len / 64;
		uint32_t m[16];
		for (size_t i = 0; i < full; ++i) { std::memcpy(m, p + i * 64, 64); block(m); }
		const size_t left = len - full * 64;
		uint8_t buf[64];
		if (left >= 56)
		{
			std::memset(buf, 0, 64); std::memcpy(buf, p + full * 64, left); buf[left] = 0x80;
			std::memcpy(m, buf, 64); block(m);
			std::memset(m, 0, 64); m[0] = bits; m[15] = (bits >> 2) | 1; block(m);
		}
		else
		{
			std::memset(buf, 0, 64);
			std::memcpy(buf, &bits, 4);
			std::memcpy(buf + 4, p + full * 64, left);
			buf[4 + left] = 0x80;
			const uint32_t tail = (bits >> 2) | 1;
			std::memcpy(buf + 60, &tail, 4);
			std::memcpy(m, buf, 64); block(m);
		}
		std::memcpy(out, h, 16);
	}

	inline bool checksum_ok(const uint8_t *data, size_t size)
	{
		if (data == nullptr || size < 32 || std::memcmp(data, "DXBC", 4) != 0)
			return false;
		uint32_t c[4];
		checksum(data, size, c);
		return std::memcmp(c, data + 4, 16) == 0;
	}

	inline bool contains(const uint8_t *p, size_t n, const char *needle)
	{
		const size_t m = std::strlen(needle);
		for (size_t i = 0; m != 0 && i + m <= n; ++i)
			if (p[i] == static_cast<uint8_t>(needle[0]) && std::memcmp(p + i, needle, m) == 0)
				return true;
		return false;
	}

	struct PatchResult
	{
		std::vector<uint8_t> code;
		int inputs  = 0;  // dcl_input_ps declarations moved to sample frequency
		int samples = 0;  // sample -> sample_b
	};

	// opcodes (d3d10tokenizedprogramformat.hpp / d3d11tokenizedprogramformat.hpp)
	constexpr uint32_t k_op_sample        = 69;
	constexpr uint32_t k_op_sample_b      = 74;
	constexpr uint32_t k_op_customdata    = 53;
	constexpr uint32_t k_op_dcl_input_ps     = 98;
	constexpr uint32_t k_op_dcl_input_ps_sgv = 99;
	constexpr uint32_t k_op_dcl_input_ps_siv = 100;
	constexpr uint32_t k_op_dcl_constant_buffer = 89;

	// `bias_cb_slot`/`bias_cb_row`/`bias_component`: the constant the game's own per-sample permutation
	// passes to sample_b (cb1[55].x = gradientAdjustMipBias). The shader must declare that constant buffer
	// with more than `bias_cb_row` entries; otherwise nothing is patched.
	inline bool patch_to_sample_rate(const uint8_t *code, size_t size, PatchResult &out,
		uint32_t bias_cb_slot = 1, uint32_t bias_cb_row = 55, uint32_t bias_component = 0)
	{
		out = PatchResult();
		if (code == nullptr || size < 32 || std::memcmp(code, "DXBC", 4) != 0)
			return false;
		uint32_t total = 0, count = 0;
		std::memcpy(&total, code + 24, 4);
		std::memcpy(&count, code + 28, 4);
		if (total != size || count == 0 || count > 64 || 32 + 4 * static_cast<size_t>(count) > size)
			return false;
		std::vector<uint32_t> offsets(count);
		std::memcpy(offsets.data(), code + 32, 4 * count);
		int shex = -1;
		for (uint32_t i = 0; i < count; ++i)
		{
			if (offsets[i] + 8 > size)
				return false;
			uint32_t csize = 0;
			std::memcpy(&csize, code + offsets[i] + 4, 4);
			if (offsets[i] + 8 + static_cast<size_t>(csize) > size)
				return false;
			if (std::memcmp(code + offsets[i], "SHEX", 4) == 0 || std::memcmp(code + offsets[i], "SHDR", 4) == 0)
				shex = static_cast<int>(i);
		}
		if (shex < 0)
			return false;
		const uint8_t *chunk = code + offsets[shex];
		uint32_t chunk_size = 0;
		std::memcpy(&chunk_size, chunk + 4, 4);
		if (chunk_size < 8 || (chunk_size & 3) != 0)
			return false;
		const uint32_t *tok = reinterpret_cast<const uint32_t *>(chunk + 8);
		const size_t ntok = chunk_size / 4;
		const uint32_t version = tok[0], length = tok[1];
		const uint32_t program_type = version >> 16, major = (version >> 4) & 0xF, minor = version & 0xF;
		if (program_type != 0 /* pixel */ || (major < 4) || (major == 4 && minor < 1) || length != ntok)
			return false;

		// Pass 1: validate the walk and that the bias constant is declared.
		bool bias_declared = false;
		for (size_t i = 2; i < ntok;)
		{
			const uint32_t t = tok[i];
			const uint32_t op = t & 0x7FF;
			size_t len = (t >> 24) & 0x7F;
			if (op == k_op_customdata)
			{
				if (i + 1 >= ntok) return false;
				len = tok[i + 1];
			}
			if (len == 0 || i + len > ntok)
				return false;
			if (op == k_op_dcl_constant_buffer && len >= 3)
			{
				// operand token, then index0 = slot, index1 = size in vec4s
				const uint32_t slot = tok[i + 2], rows = (len >= 4) ? tok[i + 3] : 0;
				if (slot == bias_cb_slot && rows > bias_cb_row)
					bias_declared = true;
			}
			i += len;
		}
		if (!bias_declared)
			return false;

		// Pass 2: rewrite.
		std::vector<uint32_t> prog;
		prog.reserve(ntok + 64);
		prog.push_back(version);
		prog.push_back(0); // length, set below
		for (size_t i = 2; i < ntok;)
		{
			uint32_t t = tok[i];
			const uint32_t op = t & 0x7FF;
			size_t len = (t >> 24) & 0x7F;
			if (op == k_op_customdata)
				len = tok[i + 1];
			if (op == k_op_dcl_input_ps || op == k_op_dcl_input_ps_siv || op == k_op_dcl_input_ps_sgv)
			{
				const uint32_t mode = (t >> 11) & 0xF;
				uint32_t to = mode;
				if (mode == 2 || mode == 3) to = 6;       // linear [centroid]               -> linear sample
				else if (mode == 4 || mode == 5) to = 7;  // linear noperspective [centroid] -> linear noperspective sample
				if (to != mode)
				{
					t = (t & ~(0xFu << 11)) | (to << 11);
					++out.inputs;
				}
				prog.push_back(t);
				prog.insert(prog.end(), tok + i + 1, tok + i + len);
			}
			else if (op == k_op_sample)
			{
				const size_t nlen = len + 3;
				if (nlen > 0x7F)
					return false;
				t = (t & ~0x7FFu & ~(0x7Fu << 24)) | k_op_sample_b | (static_cast<uint32_t>(nlen) << 24);
				prog.push_back(t);
				prog.insert(prog.end(), tok + i + 1, tok + i + len);
				// bias operand: constant buffer, 2D immediate index, select_1 of `bias_component`
				//   bits 0-1 num components (2 = 4 components), 2-3 selection mode (2 = select_1),
				//   4-5 select_1 component, 12-19 type (8 = constant buffer), 20-21 index dimension (2 = 2D).
				//   0x0020800A is the token in the game's own per-sample permutation (14043).
				prog.push_back(0x0020800Au | ((bias_component & 3u) << 4));
				prog.push_back(bias_cb_slot);
				prog.push_back(bias_cb_row);
				++out.samples;
			}
			else
				prog.insert(prog.end(), tok + i, tok + i + len);
			i += len;
		}
		if (out.inputs == 0)
			return false; // already per-sample (or nothing to do): leave the game's shader alone
		prog[1] = static_cast<uint32_t>(prog.size());

		// Re-emit the container: header, offsets, chunks in order with the SHEX one replaced.
		const uint32_t new_chunk_size = static_cast<uint32_t>(prog.size() * 4);
		const int32_t delta = static_cast<int32_t>(new_chunk_size) - static_cast<int32_t>(chunk_size);
		std::vector<uint8_t> &o = out.code;
		o.assign(code, code + size);
		const size_t chunk_start = offsets[shex] + 8;
		o.erase(o.begin() + chunk_start, o.begin() + chunk_start + chunk_size);
		const uint8_t *pb = reinterpret_cast<const uint8_t *>(prog.data());
		o.insert(o.begin() + chunk_start, pb, pb + new_chunk_size);
		std::memcpy(o.data() + offsets[shex] + 4, &new_chunk_size, 4);
		for (uint32_t i = 0; i < count; ++i)
			if (offsets[i] > offsets[shex])
			{
				const uint32_t moved = static_cast<uint32_t>(static_cast<int32_t>(offsets[i]) + delta);
				std::memcpy(o.data() + 32 + 4 * i, &moved, 4);
			}
		const uint32_t new_total = static_cast<uint32_t>(o.size());
		std::memcpy(o.data() + 24, &new_total, 4);
		uint32_t c[4];
		checksum(o.data(), o.size(), c);
		std::memcpy(o.data() + 4, c, 16);
		return true;
	}
}
