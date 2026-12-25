#pragma once

#include <stdint.h>

#define MP6RT_EFFECT_SHADOWS 1u
#define MP6RT_EFFECT_AO 2u
#define MP6RT_EFFECT_LIGHTING 4u
#define MP6RT_EFFECT_SOFT_SHADOWS 8u /* modifies shadow visibility and direct lighting */
#define MP6RT_EFFECT_AUTHORED_SHADOWS 16u /* projected light on the authored UI receivers */
#define MP6RT_EFFECT_GI 32u /* One diffuse interreflection on relit surfaces. */
/* On projected receivers bit 0 tests the caster's texture cutout.
 * Direct material lighting uses that bit for spot attenuation instead. */
#define MP6RT_RECEIVER_PROJECTED_CUTOUT 1u
#define MP6RT_RECEIVER_SHADOW_ONLY 2u
#define MP6RT_RECEIVER_AUTHORED_SHADOW 4u
#define MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW 8u
/* On relit receivers this bit restores the GX color scale after applying
 * lighting and albedo. Authored projectors use it for world shadows. */
#define MP6RT_RECEIVER_COLOR_SCALE_2 8u
/* Let the projected contact remain visible in shade from other geometry. */
#define MP6RT_RECEIVER_PROJECTED_FILL 16u
/* Only on non-projector receivers. Fill the camera-facing side of actors. */
#define MP6RT_RECEIVER_CHARACTER_FILL 16u
/* A projector below the floor sees casters beyond the receiver. */
#define MP6RT_RECEIVER_PROJECTED_REVERSE 32u
/* The game has already drawn moving contacts on this surface. */
#define MP6RT_RECEIVER_NATIVE_CONTACT 64u
/* A translucent cue can modulate shade from an independent light. */
#define MP6RT_RECEIVER_PROJECTED_OVER_SHADE 128u
/* Authored receivers can resolve the coverage of sharp projector edges.
 * Only ordinary receivers use bits 8..15 for diffuse fill lights. */
#define MP6RT_RECEIVER_PROJECTED_EDGE_AA 256u
/* Keep the original contact opacity below additive artwork. */
#define MP6RT_RECEIVER_PROJECTED_CONTACT 512u
#define MP6RT_RECEIVER_FILL_SHIFT 8u
/* Upper half of attenuation. Zero permits all self-shadowing. Nonzero
 * identifies one smooth convex object within the submitted scene. */
#define MP6RT_RECEIVER_CONVEX_OWNER_SHIFT 16u
#define MP6RT_GEOMETRY_WORLD 0u
#define MP6RT_GEOMETRY_AUTHORED_CASTER 1u
#define MP6RT_GEOMETRY_AUTHORED_RECEIVER 2u
#define MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER 3u
#define MP6RT_GEOMETRY_AUTHORED_TRANSLUCENT_CASTER 4u
#define MP6RT_GEOMETRY_CULLED_WORLD_CASTER 5u
#define MP6RT_GEOMETRY_CULLED_WORLD_AUTHORED_CASTER 6u
#define MP6RT_GEOMETRY_AO_ONLY 7u /* Camera receiver and ambient occluder. */
#define MP6RT_GEOMETRY_CULLED_AO_CASTER 8u
/* Keep ambient contact and the gameplay projection without casting a
 * second silhouette from scene lights. */
#define MP6RT_GEOMETRY_AO_AUTHORED_CASTER 9u
#define MP6RT_GEOMETRY_CULLED_AO_AUTHORED_CASTER 10u
/* World caster with a separate ground marker supplied by the game. */
#define MP6RT_GEOMETRY_NATIVE_CONTACT 11u
#define MP6RT_OPAQUE_MASK UINT32_MAX
#define MP6RT_MAX_OPACITY_MASKS 4096u
#define MP6RT_MAX_OPACITY_TEXELS (64u * 1024u * 1024u)

typedef struct mp6rt_triangle {
  float position[3][3]; /* three XYZ positions in the active camera's view space */
} mp6rt_triangle;

typedef struct mp6rt_light {
  float positionOrDirection[3]; /* view-space position or direction toward the light */
  uint32_t isPoint;
  float intensity; /* relative direct-light luminance */
  float color[3]; /* GX direct-light RGB coefficients in [0, 1] */
  uint32_t slot; /* global light slot, 0 to 7 */
  float spotDirection[3]; /* view-space direction from the emitter toward the scene */
  float cosAtten[3];
  uint32_t hasAttenuation;
  float distAtten[3];
} mp6rt_light;

typedef struct mp6rt_projector {
  float position[3];
  float axes[3][3]; /* rows transform a camera-view vector to projector view */
  float frustum[4]; /* inset tan half-FOV X, Y, caster near and far planes */
} mp6rt_projector;

/* Opaque metallic-roughness material. A zero word preserves the original
 * GX material path. The low byte stores perceptual roughness in [0,1]. */
#define MP6RT_MATERIAL_PBR 0x100u
#define MP6RT_MATERIAL_METAL 0x200u
#define MP6RT_MATERIAL_ROUGHNESS 0xffu

typedef struct mp6rt_receiver {
  float normal[3][3]; /* view-space normal at each triangle vertex */
  uint32_t lightMask; /* one bit per global light slot, zero for ineligible surfaces */
  float ambient[3]; /* GX ambient RGB coefficients in [0, 1] */
  uint32_t attenuation; /* GX attenuation and MP6RT_RECEIVER_* flags */
  /* Linear diffuse reflectance, R in bits 0..7, then G, B. The high byte
   * selects physical lights for secondary hits, independently of whether
   * the triangle is eligible for primary lighting. Zero absorbs all light. */
  uint32_t diffuse;
  uint32_t diffuseMap; /* One-based UV record in diffuseBlocks, or zero for a constant. */
  uint32_t pbr; /* MP6RT_MATERIAL_* parameters for primary and secondary hits. */
} mp6rt_receiver;

/* A filtered HSF base color tile occupies one identity block and 64
 * blocks of RGB8 linear texels. Per-triangle records hold three signed
 * UV pairs (1/1024 unit) and the distance back to the tile identity.
 * Relative addressing lets a shared scene append another camera's data. */
#define MP6RT_DIFFUSE_TILE_BLOCKS 65u
#define MP6RT_DIFFUSE_REPEAT_S (1u << 30)
#define MP6RT_DIFFUSE_REPEAT_T (1u << 31)
#define MP6RT_DIFFUSE_DISTANCE_MASK 0x3fffffffu
#define MP6RT_MAX_DIFFUSE_BLOCKS 2097152u
typedef struct mp6rt_diffuse_block {
  uint32_t word[4];
} mp6rt_diffuse_block;

typedef struct mp6rt_masked_triangle {
  float uv[3][2]; /* GX texture coordinates at the triangle's three vertices */
  uint32_t maskIndex; /* opacity mask index or MP6RT_OPAQUE_MASK */
  /* Low byte: fractional projector caster opacity [1,254], or zero. Above it,
   * MP6RT_CAMERA_OWNERS: the cameras of a shared scene that drew the triangle
   * (zero: every camera). */
  uint32_t authoredOpacity;
} mp6rt_masked_triangle;
#define MP6RT_CAMERA_OWNER_SHIFT 8u
#define MP6RT_CAMERA_OWNERS(maskedTriangle) ((maskedTriangle).authoredOpacity >> MP6RT_CAMERA_OWNER_SHIFT)
#define MP6RT_MAX_SCENE_CAMERAS 8u

typedef struct mp6rt_opacity_mask {
  uint32_t texelOffset; /* byte offset of the base mip in the R8 opacity atlas */
  uint32_t width, height;
  uint32_t wrapS, wrapT; /* GXTexWrapMode: clamp 0, repeat 1, mirror 2 */
  uint32_t filter; /* nearest 0, bilinear 1 */
  uint32_t compare0, reference0; /* GXCompare and 8-bit alpha reference */
  uint32_t operation; /* GXAlphaOp: AND, OR, XOR, XNOR */
  uint32_t compare1, reference1;
} mp6rt_opacity_mask;
