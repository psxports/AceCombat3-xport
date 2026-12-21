#ifndef AC3_HD_H
#define AC3_HD_H

#include "scene_geometry.h"
#include "vid.h"
#include "mission_actor.h"
#include "mission_effect.h"
#include "effect_objects.h"

typedef struct HD_RENDERER HD_RENDERER;
typedef struct HD_MESH HD_MESH;

typedef struct
{
    VECTORF translation;
    QUATF rotation;
    float scale;
} HD_POSE;

typedef struct
{
    uint32 position[3];
    QUATF rotation;
} HD_WORLD_POSE;

HD_RENDERER *hd_create(void);
void hd_free(HD_RENDERER *renderer);
void hd_sync_vram(HD_RENDERER *renderer);

HD_MESH *hd_create_mesh(const SCENE_GEOMETRY_MESH *input);
void hd_free_mesh(HD_MESH *mesh);

HD_WORLD_POSE hd_world_pose(const NATIVE_POSE *input);
HD_POSE hd_view_pose(const HD_WORLD_POSE camera[2], const HD_WORLD_POSE object[2], uint32 level, float phase);

/* draw inside a VID frame after syncing VRAM */
sint32 hd_draw_mesh(HD_RENDERER *renderer, const HD_MESH *mesh, const HD_POSE *pose, VID_RECT viewport, float focal, float near_plane, float far_plane, uint32 texture_window);

enum
{
    HD_MISSION_OBJECT_CAPACITY = MISSION_ACTOR_COUNT + EFFECT_OBJECT_CAPACITY
};

sint32 hd_mission_start(void);
void hd_mission_stop(void);
void hd_mission_reset(void);
void hd_mission_reseed(void);
void hd_mission_forget(uint32 slot);
void hd_mission_begin_step(void);
void hd_mission_capture_shake(uint32 first, uint32 end, sint16 x, sint16 y);
uint16 hd_mission_candidate_width(uint16 width, uint16 height);
void hd_mission_set_hud_section(const uint32 *first);

enum
{
    HD_HUD_MARKERS = 0,
    HD_HUD_PITCH = HD_HUD_MARKERS + MISSION_ACTOR_COUNT,
    HD_HUD_PITCH_FLOAT = HD_HUD_PITCH + 146,
    HD_HUD_PITCH_LABEL = HD_HUD_PITCH_FLOAT + 2,
    HD_HUD_COMPASS = HD_HUD_PITCH_LABEL + 2,
    HD_HUD_COMPASS_LABEL = HD_HUD_COMPASS + 32,
    HD_HUD_ATTITUDE = HD_HUD_COMPASS_LABEL + 16,
    HD_HUD_STEERING = HD_HUD_ATTITUDE + 10,
    HD_HUD_ANGLE_FRAME = HD_HUD_STEERING + 1,
    HD_HUD_IMPACT = HD_HUD_ANGLE_FRAME + 1,
    HD_HUD_AIM = HD_HUD_IMPACT + 1,
    HD_HUD_DIRECTION = HD_HUD_AIM + MISSION_ACTOR_COUNT,
    HD_HUD_SPEED = HD_HUD_DIRECTION + MISSION_ACTOR_COUNT,
    HD_HUD_ALTITUDE_TAPE = HD_HUD_SPEED + 2,
    HD_HUD_RADAR_CONTACT = HD_HUD_ALTITUDE_TAPE + 1,
    HD_HUD_RADAR_EFFECT = HD_HUD_RADAR_CONTACT + MISSION_ACTOR_COUNT,
    HD_HUD_POINTS = HD_HUD_RADAR_EFFECT + 32
};

enum
{
    HD_HUD_ANCHOR_BRIDGE = 2
};

sint32 hd_hud_active(void);
void hd_hud_anchor_packets(const void *packet, size_t bytes, sint32 edge);
void hd_hud_points(uint32 key, uint32 count, const XY *original, const float (*screen)[2]);
void hd_hud_bind(const void *packet, size_t stride, uint32 count, uint32 key);
void hd_mission_set_sky_packets(uint32 first, uint32 end);

enum
{
    HD_SKY_HORIZON_ROWS = 5
};

void hd_mission_begin_horizon(const uint16 angles[3], uint16 focal, uint32 mode);
void hd_mission_capture_horizon_bands(uint32 rows, uint32 bands, uint32 gradients, const uint32 *colors);
void hd_mission_capture_horizon_row(uint32 row, const SVECTOR ends[2]);
void hd_mission_capture_horizon_packet(uint32 packet, const uint8 endpoints[4]);
void hd_mission_capture_panorama_source(sint32 height, uint32 color, sint32 wide);
void hd_mission_capture_sky_panorama(uint32 packet, const SVECTOR corners[4]);

enum
{
    HD_SKY_NOISE_POINTS = 256
};

void hd_mission_begin_sky_noise(uint32 packet, sint32 x, sint32 y, sint32 z, float attenuation);
void hd_mission_capture_sky_noise_point(uint32 index, const SVECTOR *point);
void hd_mission_exclude_sky_noise_command(uint32 command);

enum
{
    HD_SKY_DOME_SEGMENTS = 24,
    HD_SKY_DOME_LEVELS = 9
};

void hd_mission_begin_sky_dome(const MATRIX *basis, uint16 focal);
void hd_mission_capture_sky_dome(uint32 packet, const SVECTOR corners[4]);

enum
{
    HD_SKY_TUNNEL_POINTS = 20,
    HD_SKY_TUNNEL_ROWS = 24,
    HD_SKY_TUNNEL_SPACING = 1024
};

void hd_mission_begin_sky_tunnel(uint32 ticks, uint32 focal);
void hd_mission_capture_sky_mode_four(uint32 first, uint32 end);
void hd_mission_set_sky_dome_range(uint32 first, uint32 end);
void hd_mission_capture_sky_dome_face(const SVECTOR *points, const uint32 *colors, const uint16 *uv, uint32 count, uint16 page, uint16 clut, uint8 blend);
void hd_mission_capture_sky_ring(uint32 packet, uint32 radial_a, uint32 radial_b, sint16 distance);

enum
{
    HD_SKY_SLICE_GROUPS = 4,
    HD_SKY_SLICE_STEPS = 16,
    HD_SKY_SLICE_POINTS = 16,
    HD_SKY_SLICE_WINDOW = 9
};

void hd_mission_begin_sky_slices(const uint32 origin[3], uint16 focal);
void hd_mission_capture_sky_slice(uint32 packet, uint16 first, uint16 second, uint16 third);
void hd_mission_set_feedback_packets(uint32 first, uint32 end);
void hd_mission_set_screen_feedback(uint32 first, uint32 end);
void hd_mission_add_screen_packets(uint32 first, uint32 end);
sint32 hd_mission_capture_hud(const DRAWENV *environment, uint32 bank);
void hd_mission_capture_view(const NATIVE_POSE *camera, const GAME_CAMERA_PROJ *projection, uint32 mode, uint32 view_actor, uint32 shot_phase);
void hd_mission_capture_world_view(const NATIVE_POSE *source, HD_WORLD_POSE pose, const GAME_CAMERA_PROJ *projection, uint32 mode, uint32 view_actor, uint32 shot_serial);
void hd_mission_capture_mesh(const SCENE_GEOMETRY_MESH *input);
void hd_mission_capture_mesh_bucket(uint32 slot, uint32 corners, uint32 face, uint32 bucket, const uint32 uv[3]);
void hd_mission_capture_subdiv_bucket(const SCENE_SUBDIV_INPUT *input, sint32 flat, uint32 face, uint32 bucket, const uint32 uv[3]);
void hd_mission_capture_sprite(const SCENE_GEOMETRY_SPRITE *input, const RESOURCE_ASSET_SOURCE *target);
void hd_mission_capture_mesh_billboard(uint32 slot, uint32 packet, uint32 bucket);
void hd_mission_capture_mesh_billboard_source(uint32 slot);
void hd_mission_capture_mesh_glow(uint32 slot, uint32 packet, uint32 bucket, XY center, uint32 width);
void hd_mission_capture_mesh_ring(uint32 slot, uint32 index, uint32 packet, uint32 bucket, uint32 radius, const VECTORF corners[4]);
void hd_mission_use_depth_palette(sint32 force_mask);
void hd_mission_set_fog_palette(const uint8 *words);
void hd_mission_animate_fog_palette(uint32 x, uint32 y, uint32 rgb, uint32 flag);
void hd_mission_copy_fog_palette(void);
void hd_mission_capture_aircraft(const SCENE_GEOMETRY_COMPOSITE *input, uint16 ticks);
void hd_mission_extend_terrain(uint32 pass, const TERRAIN_MODEL_TABLE *models, const uint16 *tiles, const uint32 origin[3]);
uint32 hd_mission_capture_terrain(const TERRAIN_MODEL_TABLE *models, const SCENE_TERRAIN_TILE *tiles, uint32 count, const uint32 origin[3], sint32 dqa, sint32 dqb);
void hd_mission_set_far_terrain_cue(sint32 dqa, sint32 dqb, const uint32 color[3]);
sint32 hd_mission_begin_far_terrain(void);
void hd_mission_end_far_terrain(void);
void hd_mission_capture_far_terrain(const VECTORF corners[4], const uint32 colors[4], const uint32 uv[3], const float edge[4]);

enum
{
    HD_PARTICLE_LINE,
    HD_PARTICLE_RIBBON,
    HD_PARTICLE_SPRITE
};

void hd_mission_capture_particle(uint32 slot, uint32 variant);
void hd_mission_set_particle_packets(uint32 first, uint32 end, XY center);
void hd_mission_forget_particle(uint32 slot);

enum
{
    HD_TRAIL_QUAD,
    HD_TRAIL_RIBBON,
    HD_TRAIL_FAMILIES
};

void hd_mission_clear_trails(void);
void hd_mission_forget_trail(uint32 family, uint32 group);
void hd_mission_capture_trail_section(uint32 family, uint32 group, uint32 section, const uint32 points[][3], sint32 tip);
void hd_mission_capture_trail_face(uint32 family, uint32 group, const uint32 sections[2], uint32 packet, sint16 first, sint16 second, sint32 line);
void hd_mission_set_trail_packets(uint32 first, uint32 end, XY center);
void hd_mission_capture_engine(uint32 slot, uint32 emitter, uint32 packet, const VECTORF glow[2][4], uint32 color);
void hd_mission_capture_heat(uint32 slot, uint32 emitter, uint32 index, const VECTORF *point, uint32 pattern_row);

enum
{
    HD_HALO_SECTORS = 16
};

void hd_mission_capture_halo(uint32 slot, const SVECTOR *center, const SVECTOR rim[HD_HALO_SECTORS], uint32 first, const uint32 packets[HD_HALO_SECTORS], uint32 end);
void hd_mission_forget_drift(uint32 slot);
void hd_mission_capture_drift(uint32 slot, const uint32 position[3], const MATRIX *matrix, uint32 shift, const SVECTOR *points, const RGBC *colors, uint32 count, uint32 first, uint32 end);
void hd_mission_capture_drift_sprite(uint32 slot, const uint32 position[3], const MATRIX *matrix, uint32 shift, const SVECTOR *points, uint32 first, uint32 end);
void hd_mission_capture_drift_billboard(uint32 slot, const uint32 position[3], uint32 size, XY offset, uint32 angle, float units_per_pixel, uint32 first, uint32 end);
void hd_mission_forget_render_effect(uint32 slot);
void hd_mission_capture_radial(uint32 slot, const uint32 position[3], float outer, float inner, uint32 sectors, uint32 bucket, uint32 first, uint32 end);

enum
{
    HD_RENDER_MESH_SECTORS = 16
};

typedef struct
{
    uint32 packet, bucket;
} HD_RENDER_MESH_SECTOR;

void hd_mission_capture_render_mesh(uint32 slot, const uint32 position[3], const MATRIX *rotation, sint32 scale, uint32 color, const HD_RENDER_MESH_SECTOR sectors[HD_RENDER_MESH_SECTORS], uint32 end);

enum
{
    HD_SEGMENT_LAYERS = 2,
    HD_SEGMENT_QUADS = 8
};

typedef struct
{
    uint32 packet[HD_SEGMENT_QUADS];
    uint8 circle;
} HD_SEGMENT_SOURCE;

void hd_mission_forget_segment(uint32 slot);
void hd_mission_capture_segment(uint32 slot, const VECTOR points[2], const XY centers[2], float scale, uint32 bucket, const HD_SEGMENT_SOURCE layers[HD_SEGMENT_LAYERS], uint32 end);
void hd_mission_capture_cockpit_effect(uint32 first, uint32 end);
void hd_mission_capture_cockpit_quad(uint32 packet, uint32 slot, uint32 kind, uint32 flip, const POINT_T points[4]);
void hd_mission_capture_scene_halo(const VECTORF *direction, uint32 color);
void hd_mission_exclude_scene_halo_packets(uint32 first, uint32 end);
void hd_mission_capture_flare(const VECTORF *direction, const VECTORF disk[4], uint32 flags, sint32 ground);
void hd_mission_exclude_flare_packets(uint32 first, uint32 end);
void hd_mission_capture_weather(uint32 layer, uint32 sample, uint32 variant, uint16 page, uint32 color, const SVECTOR corners[4]);
void hd_mission_capture_detail_strip(uint32 slot, uint32 packet, uint16 focal, const SVECTOR points[3]);
void hd_mission_capture_detail_billboard(uint32 slot, uint32 color, const SVECTOR *center);
void hd_mission_capture_detail_plane(uint32 slot, uint32 packet, uint32 bucket, const SVECTOR corners[4]);
void hd_mission_capture_detail_line_start(uint32 slot, const VECTOR *position);
void hd_mission_capture_detail_line_ends(uint32 first_slot, const SVECTOR points[3], const MATRIX *view);
void hd_mission_set_detail_line_packets(uint32 first, uint32 line_start, uint32 end, uint32 bucket);
void hd_mission_add_local_quad_packets(uint32 first, uint32 end);

enum
{
    HD_WEATHER_LAYERS = 2,
    HD_WEATHER_SAMPLES = 128,
    HD_DETAIL_STRIPS = 16,
    HD_DETAIL_LINE_GROUPS = 85,
    HD_DETAIL_LINES_PER_GROUP = 3
};

void hd_mission_end_step(void);

enum
{
    HD_MISSION_MESHES = 1,
    HD_MISSION_TERRAIN = 2,
    HD_MISSION_AIRCRAFT = 4,
    HD_MISSION_FAR_TERRAIN = 8,
    HD_MISSION_PARTICLES = 16,
    HD_MISSION_TRAILS = 32,
    HD_MISSION_ENGINES = 64,
    HD_MISSION_HALO = 128,
    HD_MISSION_DRIFT = 256,
    HD_MISSION_RADIAL = 1024,
    HD_MISSION_EFFECT_MESH = 2048,
    HD_MISSION_SEGMENTS = 4096,
    HD_MISSION_COCKPIT_EFFECT = 8192,
    HD_MISSION_SCENE_HALO = 16384,
    HD_MISSION_BACKGROUND_FLARE = 32768,
    HD_MISSION_WEATHER = 65536,
    HD_MISSION_DETAIL_STRIPS = 131072,
    HD_MISSION_DETAIL_LINES = 262144,
    HD_MISSION_DETAIL_SPRITES = 524288,
    HD_MISSION_MESH_EFFECTS = 1048576
};

sint32 hd_mission_draw_world(VID_RECT viewport, float phase, uint32 texture_window, uint32 parts);
sint32 hd_mission_prepare_heat(VID_RECT viewport);
sint32 hd_mission_draw_heat(VID_RECT viewport, float phase);
sint32 hd_mission_draw_sky(VID_RECT viewport, float phase);
sint32 hd_mission_present(float phase);
sint32 hd_mission_prepare_aircraft_shadow(float phase, uint32 texture_window);

sint32 hd_ui_start(void);
void hd_ui_capture_begin(const DRAWENV *environment, uint32 bank);
void hd_ui_capture_end(void);
void hd_software_select(sint32 hd);
void hd_software_expect_clear(void);
void hd_software_prepare(const DRAWENV *environment, uint32 bank);
void hd_software_begin(const DRAWENV *environment, uint32 bank);
void hd_software_end(uint32 bank);
sint32 hd_ui_draw(VID_RECT viewport);
void hd_ui_invalidate(void);
sint32 hd_ui_clear_display(PSX_RECT *area, uint8 level);
sint32 hd_ui_restore_display_strip(PSX_RECT *area, uint32 *pixels);
void hd_ui_record_display(void);
void hd_ui_finish_step(sint32 mission, sint32 transition);
sint32 hd_ui_blit_page(const PSX_RECT *rect, VID_RECT viewport);
sint32 hd_ui_present(void);
void hd_ui_set_phase(float phase);
void hd_ui_begin_tunnel(const uint32 *ordering, uint32 tick, uint32 texture_step, sint32 remainder, uint32 mode, uint32 elapsed,
                        const VECTOR positions[MISSION_EFFECT_RING_HISTORY], const SVECTOR angles[MISSION_EFFECT_RING_HISTORY], const uint16 palette[MISSION_EFFECT_PALETTE_COUNT]);
void hd_ui_capture_tunnel_sprite(uint32 slot, sint32 phase, const VECTOR *offset);
void hd_ui_end_tunnel_sprites(const void *packets, size_t bytes);
void hd_ui_end_tunnel(const void *packets, size_t bytes);
void hd_present_clear(void);

#endif
