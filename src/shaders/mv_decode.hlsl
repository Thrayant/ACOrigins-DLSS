// Decode AC Origins' packed motion vectors into the float2 form NGX wants.
//
// Both branches were derived from the game's own TemporalAA pixel shader (0x067B4D18),
// disassembled from the bytecode this add-on dumps at init_pipeline: the near-field decode from
// its unpacking sequence (asm lines 412-428) and the far branch from its camera-reprojection path
// (asm lines 341-360 and the movc at 479). Every constant below is transcribed from there.
//
// ---------------------------------------------------------------------------------------------
// THE INPUT HAS A VALIDITY DOMAIN. This is the part a from-scratch derivation missed, and it cost
// build P3-014 a run.
//
// t87 holds no valid motion for sky and very distant pixels. The game's TAA ignores it out there:
// past a threshold derived from CB5's MaxViewDepthParams it reprojects through the camera matrices
// instead (the movc at TAA asm line 479; the reason asm lines 341-360 exist at all). Decoding the
// garbage anyway yields motion of up to 20% of the screen - the maximum the quartic can express -
// and the sky smears into streaks. Catalogued as bug B4 in the dlss-modding skill.
//
// ---------------------------------------------------------------------------------------------
// THE PACKING, from the game's own decode (TAA asm lines 412-428):
//
//   x12 = R*4080 + floor(G*15.9375)        = R_byte*16 + high_nibble(G)   in [0,4095]
//   y12 = frac(G*15.9375)*4096 + B*255     = low_nibble(G)*256 + B_byte   in [0,4095]
//   v   = clamp(float2(x12,y12) * (1/2047) - 1, -1, 1)
//   mv  = sign(v) * |v|^4 * 0.2
//
// 15.9375 is exactly 255/16 and 4080 is exactly 255*16, so those two terms are just a byte split
// into nibbles. The scale is 1/2047 (exact literal 0.0004885198 lifted from the bytecode - NOT the
// 2/4095 you would assume from "12 bits", which is why it was checked against the raw float bits
// rather than fxc's 6-decimal printing). 2047 puts an exact zero at the midpoint of the range.
// The quartic is a companding curve: precision concentrated near zero motion. The sign is taken
// from the LINEAR value, before the magnitude is raised to the fourth power.
//
// ---------------------------------------------------------------------------------------------
// DIRECTION - settled, four independent confirmations. Do not change it.
//
// The game samples its history at (uv - mv) - TAA asm line 485:
//     mad r0.xy, v0.xyxx, cb5[1].zwzz, -r13.xyxx
// so mv is (current - previous), in UV space. DLSS wants (previous - current), which is why
// dlss.cpp passes InMVScaleX/Y = -render_width/-render_height. We emit mv exactly as the game
// encodes it and let those negative scales do the single conversion. Negating here as well would
// cancel out and produce motion pointing the wrong way. The far branch below therefore also emits
// (uv - prev_uv), the same convention as the near branch.

Texture2D<float4>   g_packed : register(t0);  // TemporalAA_Motion  (t87 at the TAA draw)
Texture2D<float4>   g_depth  : register(t1);  // TemporalAA_Depth   (t88 at the TAA draw)
RWTexture2D<float2> g_motion : register(u0);  // R16G16_FLOAT, render resolution

// Slices of the three cbuffers the TAA draw itself has bound on the pixel stage. We dispatch at that
// draw's exact position in the same deferred command list, so the contents are that frame's by
// construction - Map(WRITE_DISCARD) on a deferred context is versioned into the list. The array
// indices are the disassembly's cbN[reg] register numbers.
cbuffer TemporalAA_cbuffer : register(b0)     // the game's CB5
{
	float4 taa_consts[8];       // [2].zw = LowResSizeInv, [7] = MaxViewDepthParams
}
cbuffer PassParams_cbuffer : register(b1)     // the game's CB1
{
	float4 pass_consts[61];     // [4..6] = viewToWorld rows, [44].y = zFrontBackValue.y,
	                            // [57..60] = ClipXYZToViewPos rows
}
cbuffer InstanceParams_cbuffer : register(b2) // the game's CB3
{
	float4 instance_consts[16]; // [12..15] = worldViewProjPrevFrame rows
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint width, height;
	g_motion.GetDimensions(width, height);
	if (id.x >= width || id.y >= height)
		return;

	// t88 is LINEAR VIEW-SPACE depth, larger = farther (non-inverted). Proven by the TAA shader's
	// own far-depth logic, which takes the 3x3 MIN as "closest". It uses that neighbourhood minimum;
	// the per-pixel value is close enough here, and erring toward the near branch on a silhouette
	// edge is the safe direction.
	const float depth = g_depth.Load(int3(id.xy, 0)).r;

	const float4 max_view_depth = taa_consts[7];
	const float  far_threshold  = (max_view_depth.x - max_view_depth.y)
	                            / (max_view_depth.z - max_view_depth.w);

	float2 motion_uv;
	if (depth >= far_threshold)
	{
		// No valid t87 out here. Reproject the camera instead, step for step from the game's own
		// far branch: this pixel's UV -> clip at a fixed far depth -> view -> world -> the PREVIOUS
		// frame's clip -> previous UV.
		const float2 uv = (float2(id.xy) + 0.5) * taa_consts[2].zw;

		const float4 clip_pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, pass_consts[44].y, 1.0);

		float4 view_pos;
		view_pos.x = dot(clip_pos, pass_consts[57]);
		view_pos.y = dot(clip_pos, pass_consts[58]);
		view_pos.z = dot(clip_pos, pass_consts[59]);
		view_pos.w = dot(clip_pos, pass_consts[60]);

		const float4 world_pos = float4(view_pos.xyz / view_pos.w, 1.0);

		float4 world;
		world.x = dot(world_pos, pass_consts[4]);
		world.y = dot(world_pos, pass_consts[5]);
		world.z = dot(world_pos, pass_consts[6]);
		world.w = 1.0;

		const float prev_x = dot(world, instance_consts[12]);
		const float prev_y = dot(world, instance_consts[13]);
		const float prev_w = dot(world, instance_consts[15]);
		// GUARD, added 2026-09-03. This divide was UNGUARDED, and it is a POLE: a pixel visible now
		// that was BEHIND the camera last frame drives prev_w through zero. Measured on the sibling
		// frame-generation project at up to 122,139,932 px of motion, along a line where mv.x flips
		// sign, during a fast camera pan. DLSS consumes this buffer, so that went into the network.
		//
		// prev_w is a clip-space w, which for this projection IS the previous frame's view depth.
		// At or below zero the point was behind the previous camera and there is no previous
		// position at all, so the honest answer is ZERO - "do not reproject" - and not a number.
		//
		// ⚠ DO NOT "tighten" this into an absolute epsilon such as abs(prev_w) < 1e-5. That was
		// tried on the sibling project and rejected EXACTLY 0.0000% of every window across three
		// sessions, while the defect was still producing 1.2e8 px vectors: prev_w carries world
		// units, and a scale-free constant cannot bound a quantity that has a scale.
		// (dlss-modding methodology §25.1.)
		if (prev_w <= 0.0)
		{
			motion_uv = float2(0.0, 0.0);
		}
		else
		{
			const float2 prev_uv = (float2(prev_x, prev_y) / prev_w) * float2(0.5, -0.5) + 0.5;
			motion_uv = uv - prev_uv;

			// BACKSTOP. One full screen of motion in a frame is 1.0 UV; past that it is not a motion
			// vector whatever produced it, and a history sample a screen away is unusable to DLSS
			// regardless. On the sibling project this is the one that actually fires, and it fires
			// exactly at SCENE CUTS - where the previous camera has no relationship to this one.
			if (any(abs(motion_uv) > 1.0))
				motion_uv = float2(0.0, 0.0);
		}
	}
	else
	{
		const float3 packed = g_packed.Load(int3(id.xy, 0)).rgb;

		const float g16 = packed.g * 15.9375;          // G_byte / 16
		const float x12 = packed.r * 4080.0 + floor(g16);
		const float y12 = frac(g16) * 4096.0 + packed.b * 255.0;

		float2 v = float2(x12, y12) * (1.0 / 2047.0) - 1.0;
		v = clamp(v, -1.0, 1.0);

		// |v|^4, computed as the game does it: square the magnitude, then square that.
		const float2 magnitude = (v * v) * (v * v);
		motion_uv = sign(v) * magnitude * 0.2;
	}

	// NOTHING NON-FINITE REACHES DLSS (P4-028). A NaN in the motion field is not one bad vector
	// for one frame: DLSS carries it into its history, where it spreads, until the next reset. The
	// prev_w guard and the one-screen backstop above cannot catch one - every comparison with a
	// NaN is false - and the far branch can make one from a zero view_pos.w or an unbound cbuffer.
	// Tested on the exponent bits rather than with isnan(), which fxc may fold away as always
	// false outside IEEE-strict mode.
	const uint2 bits = asuint(motion_uv);
	if (any((bits & 0x7F800000u) == 0x7F800000u))
		motion_uv = float2(0.0, 0.0);

	g_motion[id.xy] = motion_uv;
}
