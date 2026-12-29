#include <3ds.h>
#include <citro3d.h>
#include <tex3ds.h>
#include <3ds/services/irrst.h>

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "vshader_shbin.h"

#define DATA_ROOT "sdmc:/3ds/hitman47/data"
#define PACKAGE_PATH "sdmc:/3ds/hitman47/data.c47p"
#define DEFAULT_MISSION "C1_1"
#define MAX_MISSIONS 64
#define MAX_CUTSCENES 32
#define MIN_VIEW_DIST 3000.0f
#define MAX_VIEW_LIMIT 22000.0f
#define NO_MODEL 0xFFFFFFFFu
#define NO_TEXTURE 0xFFFFFFFFu
#define MODEL_HEADER_SIZE 80u
#define MODEL_BATCH_SIZE 24u
#define MODEL_VERTEX_SIZE 18u
#define MAX_FILE_SIZE (64u * 1024u * 1024u)
#define PACKAGE_HEADER_SIZE 24u
#define PACKAGE_ENTRY_SIZE 12u
#define MAX_PACKAGE_INDEX_SIZE (16u * 1024u * 1024u)
#define CLEAR_COLOR 0x181820FF

/* Tampon de commandes GPU 1 Mo */
#define GPU_CMDBUF_SIZE 0x100000

/* Plafond d'appels de dessin par frame */
#define MAX_FRAME_DRAW_CALLS 900

/* Distance d'affichage par defaut : 160 metres (16000 unites), reglable en jeu (L/R) */
#define DEFAULT_VIEW_DIST 16000.0f

#define NEAR_PLANE 25.0f
#define FAR_PLANE 24000.0f

#define MAX_TEXTURES 2048
#define MAX_MODELS 8192
#define MAX_SCENE_OBJECTS 70000
#define FTX_FLAG_TEXTURE_POINT 0x0010u
#define FTX_FLAG_LIGHTMAP_POINT 0x0040u
#define FTX_FLAG_OPACITY_TEST 0x0200u

/* Memoire lineaire (GPU) : seuils en octets */
#define LOW_LINEAR_EVICT (10u * 1024u * 1024u)
#define LOW_LINEAR_NOSTREAM (5u * 1024u * 1024u)

/* Physique du joueur (unites = 1/100 m) */
#define STEP_UP 70.0f
#define PLAYER_MOVE_SUBSTEP 25.0f
#define GRAVITY 2500.0f
#define PLAYER_GROUND_CLEARANCE 3.0f
#define PLAYER_JUMP_SPEED 900.0f

#define ANIMATION_IDLE 0
#define ANIMATION_WALK 1
#define ANIMATION_RUN 2
#define ANIMATION_JUMP 3
#define ANIMATION_ATTACK 4

/*
 * Mettre a 1 si les textures apparaissent a l'envers (haut/bas inverse).
 */
#define TEXTURE_FLIP_V 0

/* 1 = ne pas dessiner les volumes d'aide (Ground type 22, InsideBound type 28) */
#define HIDE_HELPER_TYPES 1

/* Rend une coordonnee UV exploitable par le GPU (NaN / valeurs enormes) */
static float sanitize_uv(float v)
{
	if (!isfinite(v))
		return 0.0f;
	v = v - floorf(v);
	return v;
}

#define DISPLAY_TRANSFER_FLAGS \
	(GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | \
	 GX_TRANSFER_RAW_COPY(0) | \
	 GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | \
	 GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | \
	 GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO))

typedef struct
{
	float position[3];
	float texcoord[2];
	float color[4];
	float lightcoord[2];
} Vertex;

typedef struct
{
	uint32_t texture_id;
	uint32_t light_texture_id;
	uint32_t texture_kind;
	uint32_t first_index;
	uint32_t index_count;
	uint32_t first_vertex;
	uint32_t face_flags;
	int texture_slot;
	int light_texture_slot;
} DrawBatch;

enum
{
	INTERACTION_NONE = 0,
	INTERACTION_DOOR,
	INTERACTION_ELEVATOR,
	INTERACTION_PICKUP,
	INTERACTION_WEAPON
};

/* state : 0 = libre, 1 = chargee, 2 = echec permanent (cache negatif),
 * 3 = echec d'import a reessayer (memoire fragmentee, lecture SD...) */
typedef struct
{
	uint32_t texture_id;
	uint32_t texture_kind;
	C3D_Tex texture;
	int state;
	int refs;
	int fail_count;
	uint32_t last_used_frame;
} LoadedTexture;

typedef struct
{
	uint8_t *records;
	char *strings;
	uint32_t count;
	uint32_t archive_size;
	FILE *file;
} DataPackage;

typedef struct
{
	void *vertices;
	void *indices;
	uint32_t vertex_count;
	uint32_t index_count;
	uint32_t batch_count;
	DrawBatch *batches;
	int loaded;
	int failed;
	uint32_t retry_frame;
} Model;

typedef struct
{
	uint32_t id;
	uint32_t type;
	uint32_t model_id;
	uint8_t collision_disabled;
	uint8_t is_ladder;
	uint8_t is_hidden;
	uint8_t is_character;
	uint8_t is_guard;
	uint8_t is_target;
	uint8_t is_alive;
	uint8_t is_alerted;
	uint8_t interaction_type;
	uint8_t interaction_open;
	uint8_t interaction_variant;
	float interaction_target_y;
	float position[3];
	float patrol_origin[3];
	float patrol_phase;
	float alert_timer;
	float search_angle;
	C3D_Mtx world_matrix;
	float bounds[6];
	float center[3];
	float radius;
} SceneObject;

typedef struct
{
	uint32_t obj_index;
	float dist_sq;
} VisibleObject;

typedef struct
{
	float position[3];
	float yaw;
	float pitch;
} Camera;

typedef enum
{
	CAMERA_MODE_THIRD_PERSON = 0,
	CAMERA_MODE_FREE = 1
} CameraMode;

typedef enum
{
	MENU_PAGE_MISSIONS = 0,
	MENU_PAGE_MAIN,
	MENU_PAGE_CUTSCENES,
	MENU_PAGE_OPTIONS,
	MENU_PAGE_CREDITS,
	MENU_PAGE_CUTSCENE_VIEW,
	MENU_PAGE_SUBPAGE
} MenuPage;

#define FRONTEND_STATE_MAIN 1u
#define FRONTEND_STATE_NEW_GAME 2u
#define FRONTEND_STATE_LOAD_GAME 3u
#define FRONTEND_STATE_SELECT_LEVEL 4u
#define FRONTEND_STATE_CREDITS 5u
#define FRONTEND_STATE_INTRO 8u
#define FRONTEND_STATE_DISPLAY 11u
#define FRONTEND_STATE_CONTROLS 12u
#define FRONTEND_STATE_GRAPHICS 13u
#define FRONTEND_STATE_SOUND 7u

typedef struct
{
	float position[3];
	float yaw;
	float vy;
	uint32_t model_id;
	int scene_obj_index;
	int is_climbing;
	float ladder_top_y;
	float ladder_bottom_y;
	float ground_ny;
	int on_steep_slope;
	int animation_state;
	float animation_time;
	float attack_timer;
} Player;

static Player s_player;
static CameraMode s_camera_mode = CAMERA_MODE_THIRD_PERSON;
static float s_cam_orbit_dist = 360.0f;
static float s_cam_orbit_pitch = 0.20f;
static float s_cam_orbit_yaw = 0.0f;
static float s_cam_target_y = 0.0f;
static C3D_FogLut s_fog_lut;
static int s_fog_enabled = 1;
static float s_view_dist = DEFAULT_VIEW_DIST;
static float s_cutscene_time = 0.0f;
static float s_cutscene_center[3] = {0.0f, 0.0f, 0.0f};
static float s_cutscene_distance = 0.0f;

/* Missions */
static char s_mission_name[48] = DEFAULT_MISSION;
static char s_mission_names[MAX_MISSIONS][48];
static int s_mission_count = 0;
static char s_cutscene_names[MAX_CUTSCENES][48];
static int s_cutscene_count = 0;
static int s_frontend_main_available;
static int s_frontend_options_available;
static int s_frontend_scene;
static uint32_t s_frontend_state_id;
static int s_spawn_fallback = 0;

static DVLB_s *s_shader_binary;
static shaderProgram_s s_shader_program;
static C3D_Mtx s_projection;
static C3D_RenderTarget *s_top_target;
static int s_projection_location = -1;
static int s_model_view_location = -1;

static C3D_Tex s_white_texture;
static int s_white_texture_initialized = 0;
static C3D_Tex s_modulation_white_texture;
static int s_modulation_white_texture_initialized = 0;

static Model s_models[MAX_MODELS];
static Model s_hitman_model;
static int s_hitman_model_loaded = 0;
static int s_hitman_head_slot = -1;
static int s_hitman_suit_slot = -1;
static LoadedTexture s_texture_cache[MAX_TEXTURES];
static uint32_t s_texture_cache_count = 0;
static SceneObject s_scene_objects[MAX_SCENE_OBJECTS];
static uint32_t s_scene_object_count = 0;
static VisibleObject s_visible_objects[MAX_SCENE_OBJECTS];
static Camera s_camera;
static uint32_t s_mission_index = 0;
static int s_target_scene_object = -1;
static int s_exit_trigger_valid = 0;
static float s_exit_trigger_bounds[6];
static int s_mission_target_alive = 1;
static int s_mission_complete = 0;
static int s_mission_failed = 0;
static float s_player_health = 100.0f;
static char s_mission_message[160] = "";
static uint8_t s_mission_success[MAX_MISSIONS];
static int s_inventory_open = 0;
static int s_map_open = 0;
static uint8_t s_door_states[MAX_SCENE_OBJECTS];
static uint8_t *s_script_data = NULL;
static size_t s_script_size = 0;
static int s_script_event_dialogue = 0;
static int s_script_event_objective = 0;
static int s_script_event_alarm = 0;
static int s_script_alarm_triggered = 0;
static int s_ndsp_initialized = 0;
static int s_audio_playing = 0;
static ndspWaveBuf s_audio_wavebuf;
static int16_t *s_audio_pcm = NULL;

static void save_game_state(void)
{
	const char *save_path = "sdmc:/3ds/hitman47/save.bin";
	const char *temp_path = "sdmc:/3ds/hitman47/save.bin.tmp";
	FILE *file = fopen(temp_path, "wb");
	uint8_t header[16];
	uint32_t saved_object_count = s_scene_object_count < MAX_SCENE_OBJECTS
		? s_scene_object_count : MAX_SCENE_OBJECTS;

	if (!file)
		return;
	memset(header, 0, sizeof(header));
	memcpy(header, "C47S", 4);
	header[4] = 1;
	header[5] = (uint8_t)s_mission_count;
	header[6] = (uint8_t)s_fog_enabled;
	memcpy(header + 8, &(uint32_t){(uint32_t)s_view_dist}, sizeof(uint32_t));
	header[12] = (uint8_t)(saved_object_count & 0xffu);
	header[13] = (uint8_t)((saved_object_count >> 8) & 0xffu);
	header[14] = (uint8_t)((saved_object_count >> 16) & 0xffu);
	header[15] = (uint8_t)((saved_object_count >> 24) & 0xffu);
	fwrite(header, 1, sizeof(header), file);
	fwrite(s_mission_success, 1, s_mission_count, file);
	fwrite(s_door_states, 1, saved_object_count, file);
	if (fclose(file) != 0)
		return;
	remove(save_path);
	rename(temp_path, save_path);
}

static void load_game_state(void)
{
	FILE *file = fopen("sdmc:/3ds/hitman47/save.bin", "rb");
	uint8_t header[16];
	uint32_t saved_view_dist;
	uint32_t saved_mission_count;

	memset(s_mission_success, 0, sizeof(s_mission_success));
	if (!file)
		return;
	if (fread(header, 1, sizeof(header), file) == sizeof(header)
		&& memcmp(header, "C47S", 4) == 0
		&& header[4] == 1
		&& header[5] <= MAX_MISSIONS)
	{
		s_fog_enabled = header[6] ? 1 : 0;
		memcpy(&saved_view_dist, header + 8, sizeof(saved_view_dist));
		if (saved_view_dist >= (uint32_t)MIN_VIEW_DIST
			&& saved_view_dist <= (uint32_t)MAX_VIEW_LIMIT)
			s_view_dist = (float)saved_view_dist;
		if (header[5] <= s_mission_count)
		{
			fread(s_mission_success, 1, header[5], file);
			saved_mission_count = header[5];
			if (saved_mission_count > 0
				&& saved_mission_count <= MAX_MISSIONS)
			{
				uint32_t saved_object_count;
				memcpy(&saved_object_count, header + 12, sizeof(saved_object_count));
				if (saved_object_count > 0
					&& saved_object_count <= MAX_SCENE_OBJECTS)
					fread(s_door_states, 1, saved_object_count, file);
			}
		}
		fog_apply();
	}
	fclose(file);
}
static int s_inventory_keys = 0;
static int s_inventory_medkits = 0;
static int s_weapon_equipped = 0;
static int s_weapon_ammo = 0;

static int bytes_contains(const uint8_t *data, size_t size, const char *needle)
{
	size_t needle_size = strlen(needle);
	size_t i;

	if (!needle_size || needle_size > size)
		return 0;
	for (i = 0; i <= size - needle_size; ++i)
	{
		if (memcmp(data + i, needle, needle_size) == 0)
			return 1;
	}
	return 0;
}

static void interpret_mission_scripts(const char *mission_name)
{
	char path[160];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t record_count, records_offset, strings_offset, strings_size;
	uint32_t record_index;

	s_script_event_dialogue = 0;
	s_script_event_objective = 0;
	s_script_event_alarm = 0;
	s_script_alarm_triggered = 0;
	if (s_script_data)
	{
		free(s_script_data);
		s_script_data = NULL;
		s_script_size = 0;
	}
	snprintf(path, sizeof(path), "%s/scene/%s.c47sc", DATA_ROOT, mission_name);
	if (!read_file(path, &data, &size) || size < 28
		|| memcmp(data, "C47B", 4) != 0 || read_u16(data + 4) != 1)
	{
		free(data);
		return;
	}

	record_count = read_u32(data + 8);
	records_offset = read_u32(data + 12);
	strings_offset = read_u32(data + 16);
	strings_size = read_u32(data + 20);
	if (records_offset != 28
		|| record_count > (size - records_offset) / 16
		|| strings_offset > size
		|| strings_size > size - strings_offset)
	{
		free(data);
		return;
	}

	s_script_data = data;
	s_script_size = size;
	for (record_index = 0; record_index < record_count; ++record_index)
	{
		const uint8_t *record = data + records_offset + record_index * 16;
		uint32_t name_offset = read_u32(record);
		uint32_t payload_offset = read_u32(record + 4);
		uint32_t payload_size = read_u32(record + 8);
		char name[128];
		uint8_t *payload;

		if (name_offset >= strings_size
			|| payload_offset > size
			|| payload_size > size - payload_offset)
			continue;
		if (!read_string(data + strings_offset, strings_size,
			name_offset, name, sizeof(name)))
			continue;
		payload = data + payload_offset;
		if (payload_size > 0
			&& (strstr(name, "RedDragon") || strstr(name, "Negotiator")))
		{
			if (bytes_contains(payload, payload_size, "Conversation"))
				s_script_event_dialogue = 1;
			if (bytes_contains(payload, payload_size, "CreateObjective"))
				s_script_event_objective = 1;
			if (bytes_contains(payload, payload_size, "Alarm"))
				s_script_event_alarm = 1;
		}
	}

	if (s_script_event_dialogue)
	{
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Script interprete : dialogue negociateur actif.");
	}
}

static void stop_mission_audio(void)
{
	if (s_audio_playing)
		ndspChnWaveBufClear(0);
	s_audio_playing = 0;
	if (s_audio_pcm)
	{
		linearFree(s_audio_pcm);
		s_audio_pcm = NULL;
	}
	memset(&s_audio_wavebuf, 0, sizeof(s_audio_wavebuf));
}

static void load_mission_audio(const char *mission_name)
{
	char index_path[160];
	char pcm_path[160];
	uint8_t *index_data = NULL;
	uint8_t *pcm_data = NULL;
	size_t index_size = 0;
	size_t pcm_size = 0;
	uint32_t track_count, record_size, rate, sample_count, pcm_offset, pcm_length;

	stop_mission_audio();
	if (!s_ndsp_initialized)
		return;
	snprintf(index_path, sizeof(index_path), "%s/audio/%s.c47a",
		DATA_ROOT, mission_name);
	if (!read_file(index_path, &index_data, &index_size) || index_size < 16
		|| memcmp(index_data, "C47A", 4) != 0
		|| read_u16(index_data + 4) != 1)
	{
		free(index_data);
		return;
	}

	track_count = read_u32(index_data + 8);
	record_size = read_u32(index_data + 12);
	if (track_count == 0 || record_size != 20
		|| index_size != 16u + track_count * record_size)
	{
		free(index_data);
		return;
	}

	rate = read_u32(index_data + 16);
	sample_count = read_u32(index_data + 20);
	pcm_offset = read_u32(index_data + 24);
	pcm_length = read_u32(index_data + 28);
	snprintf(pcm_path, sizeof(pcm_path), "%s/audio/%s.pcm",
		DATA_ROOT, mission_name);
	if (!read_file(pcm_path, &pcm_data, &pcm_size)
		|| pcm_offset > pcm_size
		|| pcm_length > pcm_size - pcm_offset
		|| sample_count == 0
		|| pcm_length != sample_count * 2u
		|| rate < 8000u || rate > 48000u)
	{
		free(index_data);
		free(pcm_data);
		return;
	}

	s_audio_pcm = (int16_t *)linearAlloc(pcm_length);
	if (!s_audio_pcm)
	{
		free(index_data);
		free(pcm_data);
		return;
	}
	memcpy(s_audio_pcm, pcm_data + pcm_offset, pcm_length);
	memset(&s_audio_wavebuf, 0, sizeof(s_audio_wavebuf));
	s_audio_wavebuf.data_pcm16 = s_audio_pcm;
	s_audio_wavebuf.nsamples = sample_count;
	DSP_FlushDataCache(s_audio_pcm, pcm_length);
	ndspChnReset(0);
	ndspChnSetFormat(0, NDSP_FORMAT_MONO_PCM16);
	ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
	ndspChnSetRate(0, rate);
	ndspChnWaveBufAdd(0, &s_audio_wavebuf);
	s_audio_playing = 1;
	free(index_data);
	free(pcm_data);
}

static uint8_t *s_tex_index_data = NULL;
static size_t s_tex_index_size = 0;

static uint32_t s_drawn_objects = 0;
static uint32_t s_drawn_triangles = 0;
static uint32_t s_draw_calls = 0;

/* Statistiques / debug */
static uint32_t s_frame = 0;
static uint32_t s_tex_loaded = 0;
static uint32_t s_tex_failed = 0;
static uint32_t s_models_loaded = 0;
static uint32_t s_models_failed = 0;
static uint32_t s_fail_logged = 0;

static DataPackage s_package;
static FILE *s_log;
static char s_error[256];
static int s_citro3d_initialized;
static int s_package_state;

static void log_message(const char *message);
static void evict_far_models(int max_unloads);
static void model_release(Model *model);

static uint16_t read_u16(const uint8_t *data)
{
	return (uint16_t)(data[0] | ((uint16_t)data[1] << 8));
}

static uint32_t read_u32(const uint8_t *data)
{
	return (uint32_t)data[0]
		| ((uint32_t)data[1] << 8)
		| ((uint32_t)data[2] << 16)
		| ((uint32_t)data[3] << 24);
}

static float read_f32(const uint8_t *data)
{
	uint32_t bits = read_u32(data);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

static void log_message(const char *message)
{
	if (s_log)
	{
		fprintf(s_log, "%s\n", message);
		fflush(s_log);
	}
}

/* Log limite pour ne pas remplir la SD si tout echoue */
static void log_failure(const char *format, uint32_t a, uint32_t b)
{
	char line[200];
	if (s_fail_logged >= 200)
		return;
	++s_fail_logged;
	snprintf(line, sizeof(line), format, (unsigned long)a, (unsigned long)b);
	log_message(line);
}

static int package_path_is_valid(const char *path)
{
	const char *segment = path;

	if (!path || !*path || *path == '/' || strchr(path, '\\'))
		return 0;
	for (;;)
	{
		const char *separator = strchr(segment, '/');
		size_t length = separator ? (size_t)(separator - segment) : strlen(segment);
		if (length == 0 || (length == 1 && segment[0] == '.')
			|| (length == 2 && segment[0] == '.' && segment[1] == '.'))
			return 0;
		if (!separator)
			return 1;
		segment = separator + 1;
	}
}

static void package_set_error(const char *message)
{
	snprintf(s_error, sizeof(s_error), "%s", message);
	log_message(s_error);
}

static int package_init(void)
{
	uint8_t header[PACKAGE_HEADER_SIZE];
	long file_size;
	uint32_t entry_count;
	uint32_t records_offset;
	uint32_t strings_offset;
	uint32_t strings_size;
	uint32_t index;
	const char *previous_path = NULL;
	size_t index_size;

	if (s_package_state != 0)
		return s_package_state;

	s_package.file = fopen(PACKAGE_PATH, "rb");
	if (!s_package.file)
	{
		s_package_state = 2;
		return s_package_state;
	}

	if (fseek(s_package.file, 0, SEEK_END) != 0
		|| (file_size = ftell(s_package.file)) < (long)PACKAGE_HEADER_SIZE
		|| (unsigned long)file_size > 0x7FFFFFFFul
		|| fseek(s_package.file, 0, SEEK_SET) != 0
		|| fread(header, 1, sizeof(header), s_package.file) != sizeof(header))
		goto invalid;

	entry_count = read_u32(header + 8);
	records_offset = read_u32(header + 12);
	strings_offset = read_u32(header + 16);
	strings_size = read_u32(header + 20);
	if (memcmp(header, "C47P", 4) != 0 || read_u16(header + 4) != 1
		|| read_u16(header + 6) != 0
		|| records_offset != PACKAGE_HEADER_SIZE
		|| entry_count > ((uint32_t)file_size - PACKAGE_HEADER_SIZE)
			/ PACKAGE_ENTRY_SIZE
		|| strings_offset != PACKAGE_HEADER_SIZE
			+ entry_count * PACKAGE_ENTRY_SIZE
		|| strings_size > MAX_PACKAGE_INDEX_SIZE
		|| strings_offset > (uint32_t)file_size
		|| strings_size > (uint32_t)file_size - strings_offset)
		goto invalid;

	index_size = (size_t)entry_count * PACKAGE_ENTRY_SIZE;
	s_package.records = malloc(index_size ? index_size : 1);
	s_package.strings = malloc(strings_size ? strings_size : 1);
	if (!s_package.records || !s_package.strings
		|| fseek(s_package.file, (long)records_offset, SEEK_SET) != 0
		|| fread(s_package.records, 1, index_size, s_package.file) != index_size
		|| fread(s_package.strings, 1, strings_size, s_package.file) != strings_size)
		goto invalid;

	s_package.count = entry_count;
	s_package.archive_size = (uint32_t)file_size;
	for (index = 0; index < entry_count; ++index)
	{
		const uint8_t *record = s_package.records + index * PACKAGE_ENTRY_SIZE;
		uint32_t path_offset = read_u32(record);
		uint32_t data_offset = read_u32(record + 4);
		uint32_t data_size = read_u32(record + 8);
		const char *entry_path;
		const char *path_end;

		if (path_offset >= strings_size
			|| data_offset < strings_offset + strings_size
			|| data_offset > s_package.archive_size
			|| data_size > s_package.archive_size - data_offset)
			goto invalid;
		entry_path = s_package.strings + path_offset;
		path_end = memchr(entry_path, '\0', strings_size - path_offset);
		if (!path_end || !package_path_is_valid(entry_path)
			|| (previous_path && strcmp(previous_path, entry_path) >= 0))
			goto invalid;
		previous_path = entry_path;
	}

	s_package_state = 1;
	log_message("Paquet data.c47p charge");
	return s_package_state;

invalid:
	if (s_package.file)
		fclose(s_package.file);
	s_package.file = NULL;
	free(s_package.records);
	free(s_package.strings);
	memset(&s_package, 0, sizeof(s_package));
	s_package_state = -1;
	package_set_error("Le paquet data.c47p est invalide ou tronque.");
	return s_package_state;
}

static int package_read_file(const char *relative_path,
	uint8_t **contents, size_t *size)
{
	uint32_t lower = 0;
	uint32_t upper = s_package.count;
	uint8_t *buffer;

	while (lower < upper)
	{
		uint32_t middle = lower + (upper - lower) / 2;
		const uint8_t *record = s_package.records + middle * PACKAGE_ENTRY_SIZE;
		const char *entry_path = s_package.strings + read_u32(record);
		int comparison = strcmp(relative_path, entry_path);
		if (comparison == 0)
		{
			uint32_t data_offset = read_u32(record + 4);
			uint32_t data_size = read_u32(record + 8);
			if (data_size > MAX_FILE_SIZE
				|| fseek(s_package.file, (long)data_offset, SEEK_SET) != 0)
				return 0;
			buffer = malloc(data_size ? data_size : 1);
			if (!buffer)
				return 0;
			if (data_size && fread(buffer, 1, data_size, s_package.file) != data_size)
			{
				free(buffer);
				return 0;
			}
			*contents = buffer;
			*size = data_size;
			return 1;
		}
		if (comparison < 0)
			upper = middle;
		else
			lower = middle + 1;
	}

	return 0;
}

static int read_file(const char *path, uint8_t **contents, size_t *size)
{
	FILE *file;
	long file_size;
	uint8_t *buffer;
	int package_state = package_init();

	if (package_state < 0)
		return 0;
	if (package_state == 1)
	{
		size_t root_length = strlen(DATA_ROOT);
		if (strncmp(path, DATA_ROOT, root_length) != 0 || path[root_length] != '/')
			return 0;
		return package_read_file(path + root_length + 1, contents, size);
	}

	file = fopen(path, "rb");
	if (!file)
		return 0;
	if (fseek(file, 0, SEEK_END) != 0 || (file_size = ftell(file)) < 0
		|| (unsigned long)file_size > MAX_FILE_SIZE
		|| fseek(file, 0, SEEK_SET) != 0)
	{
		fclose(file);
		return 0;
	}

	buffer = malloc(file_size ? (size_t)file_size : 1);
	if (!buffer)
	{
		fclose(file);
		return 0;
	}
	if (file_size && fread(buffer, 1, (size_t)file_size, file) != (size_t)file_size)
	{
		free(buffer);
		fclose(file);
		return 0;
	}
	fclose(file);
	*contents = buffer;
	*size = (size_t)file_size;
	return 1;
}

static int read_string(const uint8_t *table, size_t table_size,
	size_t offset, char *output, size_t output_size)
{
	const uint8_t *end;
	size_t length;

	if (offset >= table_size)
		return 0;
	end = memchr(table + offset, 0, table_size - offset);
	if (!end)
		return 0;
	length = (size_t)(end - (table + offset));
	if (length >= output_size)
		return 0;
	memcpy(output, table + offset, length);
	output[length] = '\0';
	return 1;
}

static int find_mission_index(const char *mission_name, uint32_t *mission_index)
{
	char path[128];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t mission_count;
	uint32_t strings_size;
	uint32_t strings_offset;
	uint32_t index;
	int found = 0;

	snprintf(path, sizeof(path), "%s/index.bin", DATA_ROOT);
	if (!read_file(path, &data, &size) || size < 20
		|| memcmp(data, "C47I", 4) != 0 || read_u16(data + 4) != 1)
		goto done;

	mission_count = read_u16(data + 6);
	strings_size = read_u32(data + 12);
	strings_offset = read_u32(data + 16);
	if (mission_count > (size - 20) / 36
		|| strings_offset != 20 + mission_count * 36
		|| strings_offset > size || strings_size != size - strings_offset)
		goto done;

	for (index = 0; index < mission_count; ++index)
	{
		const uint8_t *record = data + 20 + index * 36;
		char name[64];
		if (read_string(data + strings_offset, strings_size,
			read_u32(record), name, sizeof(name)) && strcmp(name, mission_name) == 0)
		{
			*mission_index = index;
			found = 1;
			break;
		}
	}

done:
	free(data);
	return found;
}

static int is_primary_mission_name(const char *name)
{
	return name[0] == 'C'
		&& name[1] >= '0' && name[1] <= '9'
		&& name[2] == '_'
		&& name[3] >= '0' && name[3] <= '9'
		&& name[4] == '\0';
}

/* Lit la liste des missions de index.bin (l'ordre = l'indice de mission) */
static int load_mission_list(void)
{
	char path[128];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t mission_count;
	uint32_t strings_size;
	uint32_t strings_offset;
	uint32_t index;

	s_mission_count = 0;
	s_cutscene_count = 0;
	s_frontend_main_available = 0;
	s_frontend_options_available = 0;
	snprintf(path, sizeof(path), "%s/index.bin", DATA_ROOT);
	if (!read_file(path, &data, &size) || size < 20
		|| memcmp(data, "C47I", 4) != 0 || read_u16(data + 4) != 1)
		goto done;

	mission_count = read_u16(data + 6);
	strings_size = read_u32(data + 12);
	strings_offset = read_u32(data + 16);
	if (mission_count > (size - 20) / 36
		|| strings_offset != 20 + mission_count * 36
		|| strings_offset > size || strings_size != size - strings_offset)
		goto done;

	for (index = 0; index < mission_count && index < MAX_MISSIONS; ++index)
	{
		const uint8_t *record = data + 20 + index * 36;
		char name[48];
		if (!read_string(data + strings_offset, strings_size,
			read_u32(record), name, sizeof(name)))
			continue;
		if (is_primary_mission_name(name)
			&& s_mission_count < MAX_MISSIONS)
		{
			snprintf(s_mission_names[s_mission_count],
				sizeof(s_mission_names[s_mission_count]), "%s", name);
			s_mission_count++;
		}
		else if (strcmp(name, "Frontend_Main") == 0)
			s_frontend_main_available = 1;
		else if (strcmp(name, "Frontend_Options") == 0)
			s_frontend_options_available = 1;
		else if (strncmp(name, "Cutscene_", 9) == 0
			&& s_cutscene_count < MAX_CUTSCENES)
		{
			snprintf(s_cutscene_names[s_cutscene_count],
				sizeof(s_cutscene_names[s_cutscene_count]), "%s", name);
			s_cutscene_count++;
		}
	}

done:
	free(data);
	return s_mission_count;
}

/*
 * Cherche le nom du fichier de texture dans l'index pour la mission demandee.
 */
static int find_texture_asset(uint32_t mission_index, uint32_t texture_id,
	uint32_t texture_kind, char *asset_name, size_t asset_name_size)
{
	char path[128];
	uint32_t count;
	uint32_t strings_offset;
	uint32_t strings_size;
	uint32_t index;

	if (!s_tex_index_data)
	{
		snprintf(path, sizeof(path), "%s/tex/index.bin", DATA_ROOT);
		if (!read_file(path, &s_tex_index_data, &s_tex_index_size))
			return 0;
	}

	if (s_tex_index_size < 20 || memcmp(s_tex_index_data, "C47T", 4) != 0
		|| read_u16(s_tex_index_data + 4) != 1)
		return 0;

	count = read_u32(s_tex_index_data + 8);
	strings_offset = read_u32(s_tex_index_data + 12);
	strings_size = read_u32(s_tex_index_data + 16);
	if (count > (s_tex_index_size - 20) / 36
		|| strings_offset != 20 + count * 36
		|| strings_offset > s_tex_index_size
		|| strings_size != s_tex_index_size - strings_offset)
		return 0;

	for (index = 0; index < count; ++index)
	{
		const uint8_t *record = s_tex_index_data + 20 + index * 36;
		if (read_u32(record) == mission_index
			&& read_u32(record + 4) == texture_id
			&& read_u32(record + 20) == texture_kind)
		{
			if (read_string(s_tex_index_data + strings_offset, strings_size,
				read_u32(record + 24), asset_name, asset_name_size))
				return 1;
		}
	}

	return 0;
}

/*
 * Recherche une texture par son nom d'origine (ex: Hitman_Head_01, Hitman_Openjacket)
 */
static int find_texture_asset_by_name(uint32_t mission_index,
	const char *name_to_find, char *asset_name, size_t asset_name_size)
{
	char path[128];
	uint32_t count, strings_offset, strings_size, index;

	if (!s_tex_index_data)
	{
		snprintf(path, sizeof(path), "%s/tex/index.bin", DATA_ROOT);
		if (!read_file(path, &s_tex_index_data, &s_tex_index_size))
			return 0;
	}

	if (s_tex_index_size < 20 || memcmp(s_tex_index_data, "C47T", 4) != 0
		|| read_u16(s_tex_index_data + 4) != 1)
		return 0;

	count = read_u32(s_tex_index_data + 8);
	strings_offset = read_u32(s_tex_index_data + 12);
	strings_size = read_u32(s_tex_index_data + 16);
	if (count > (s_tex_index_size - 20) / 36
		|| strings_offset != 20 + count * 36
		|| strings_offset > s_tex_index_size
		|| strings_size != s_tex_index_size - strings_offset)
		return 0;

	for (index = 0; index < count; ++index)
	{
		const uint8_t *record = s_tex_index_data + 20 + index * 36;
		char tex_name[64];
		if (read_u32(record) == mission_index
			&& read_string(s_tex_index_data + strings_offset, strings_size,
			read_u32(record + 28), tex_name, sizeof(tex_name)))
		{
			if (strcmp(tex_name, name_to_find) == 0)
			{
				if (read_string(s_tex_index_data + strings_offset, strings_size,
					read_u32(record + 24), asset_name, asset_name_size))
					return 1;
			}
		}
	}
	return 0;
}

/* Libere les textures qui ne sont plus referencees (refs == 0) par ordre LRU.
 * Permet d'eviter la suppression immediate et les clignotements blanc. */
static int evict_unreferenced_textures(int max_evicts)
{
	int freed = 0;
	uint32_t i;
	while (freed < max_evicts)
	{
		int oldest_slot = -1;
		uint32_t oldest_frame = 0xFFFFFFFFu;
		for (i = 0; i < s_texture_cache_count; ++i)
		{
			LoadedTexture *t = &s_texture_cache[i];
			if (t->state == 1 && t->refs == 0)
			{
				if (t->last_used_frame < oldest_frame)
				{
					oldest_frame = t->last_used_frame;
					oldest_slot = (int)i;
				}
			}
		}
		if (oldest_slot < 0)
			break;
		C3D_TexDelete(&s_texture_cache[oldest_slot].texture);
		s_texture_cache[oldest_slot].state = 0;
		s_texture_cache[oldest_slot].refs = 0;
		if (s_tex_loaded > 0)
			s_tex_loaded--;
		freed++;
	}
	return freed;
}

/* transient = 1 si l'echec vient d'un manque de memoire (on reessaiera) */
static int load_texture(uint32_t mission_index, uint32_t texture_id,
	uint32_t texture_kind, LoadedTexture *texture, int *transient)
{
	char asset_name[128];
	char path[256];
	uint8_t *file_data = NULL;
	size_t file_size = 0;
	Tex3DS_Texture imported;

	*transient = 0;
	if (texture_id == NO_TEXTURE)
		return 0;

	if (!find_texture_asset(mission_index, texture_id, texture_kind,
		asset_name, sizeof(asset_name)))
	{
		uint32_t fallback_kind =
			texture_kind == 2 ? 1u : 2u;
		if (!find_texture_asset(mission_index, texture_id,
			fallback_kind, asset_name, sizeof(asset_name)))
		{
			log_failure("tex %lu (kind %lu): absente de l'index", texture_id, texture_kind);
			return 0;
		}
	}

	/* Les sous-dossiers sont autorises, mais pas ".." ni "\\" */
	if (!package_path_is_valid(asset_name))
	{
		log_failure("tex %lu (kind %lu): chemin invalide", texture_id, texture_kind);
		return 0;
	}

	snprintf(path, sizeof(path), "%s/tex/%s", DATA_ROOT, asset_name);
	if (!read_file(path, &file_data, &file_size))
	{
		log_failure("tex %lu (kind %lu): fichier illisible/absent", texture_id, texture_kind);
		return 0;
	}

	if (linearSpaceFree() < LOW_LINEAR_NOSTREAM)
		evict_unreferenced_textures(8);

	imported = Tex3DS_TextureImport(file_data, file_size,
		&texture->texture, NULL, false);
	if (!imported && linearSpaceFree() < LOW_LINEAR_EVICT)
	{
		/* Memoire fragmentee : purger les textures inactives et reessayer une fois */
		if (evict_unreferenced_textures(8) > 0)
		{
			imported = Tex3DS_TextureImport(file_data, file_size,
				&texture->texture, NULL, false);
		}
	}
	free(file_data);
	if (!imported)
	{
		if (linearSpaceFree() < LOW_LINEAR_NOSTREAM)
		{
			*transient = 1;
			log_failure("tex %lu (kind %lu): memoire GPU pleine", texture_id, texture_kind);
		}
		else
		{
			/* Memoire fragmentee ou t3x invalide : on reessaie quelques fois */
			*transient = 2;
			log_failure("tex %lu (kind %lu): import t3x refuse (reessai)", texture_id, texture_kind);
		}
		return 0;
	}
	Tex3DS_TextureFree(imported);

	C3D_TexSetFilter(&texture->texture, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetFilterMipmap(&texture->texture, GPU_LINEAR);
	C3D_TexSetWrap(&texture->texture, GPU_REPEAT, GPU_REPEAT);
	return 1;
}

/* Retourne le slot (refs incremente) ou -1. *transient = 1 : reessayer plus tard. */
static int get_texture_slot(uint32_t mission_index, uint32_t texture_id,
	uint32_t texture_kind, int *transient)
{
	uint32_t i;
	int free_slot = -1;
	int retry_slot = -1;
	int load_status = 0;
	int prior_fails = 0;
	LoadedTexture *slot;

	*transient = 0;
	if (texture_id == NO_TEXTURE)
		return -1;

	for (i = 0; i < s_texture_cache_count; ++i)
	{
		LoadedTexture *t = &s_texture_cache[i];
		if (t->state == 0)
		{
			if (free_slot < 0)
				free_slot = (int)i;
			continue;
		}
		if (t->texture_id == texture_id && t->texture_kind == texture_kind)
		{
			if (t->state == 1)
			{
				t->refs++;
				t->last_used_frame = s_frame;
				return (int)i;
			}
			if (t->state == 3)
			{
				retry_slot = (int)i;
				break;
			}
			return -1; /* echec permanent deja connu */
		}
	}

	if (retry_slot >= 0)
	{
		free_slot = retry_slot;
		prior_fails = s_texture_cache[retry_slot].fail_count;
	}
	else if (free_slot < 0)
	{
		if (s_texture_cache_count >= MAX_TEXTURES)
		{
			if (evict_unreferenced_textures(4) > 0)
			{
				for (i = 0; i < s_texture_cache_count; ++i)
				{
					if (s_texture_cache[i].state == 0)
					{
						free_slot = (int)i;
						break;
					}
				}
			}
			if (free_slot < 0)
			{
				*transient = 1;
				return -1;
			}
		}
		else
		{
			free_slot = (int)s_texture_cache_count++;
		}
		memset(&s_texture_cache[free_slot], 0, sizeof(s_texture_cache[free_slot]));
	}

	slot = &s_texture_cache[free_slot];
	if (load_texture(mission_index, texture_id, texture_kind, slot, &load_status))
	{
		slot->texture_id = texture_id;
		slot->texture_kind = texture_kind;
		slot->state = 1;
		slot->refs = 1;
		slot->last_used_frame = s_frame;
		slot->fail_count = 0;
		s_tex_loaded++;
		return free_slot;
	}

	if (load_status == 1)
	{
		/* Memoire pleine : le modele sera retente plus tard */
		*transient = 1;
		return -1;
	}

	if (load_status == 2 && prior_fails + 1 < 3)
	{
		/* Import refuse : on garde la trace et on fait retenter le modele */
		slot->texture_id = texture_id;
		slot->texture_kind = texture_kind;
		slot->state = 3;
		slot->refs = 0;
		slot->fail_count = prior_fails + 1;
		*transient = 1;
		return -1;
	}

	slot->texture_id = texture_id;
	slot->texture_kind = texture_kind;
	slot->state = 2;
	slot->refs = 0;
	s_tex_failed++;
	return -1;
}

static void texture_release(int slot_index)
{
	LoadedTexture *t;
	if (slot_index < 0 || (uint32_t)slot_index >= s_texture_cache_count)
		return;
	t = &s_texture_cache[slot_index];
	if (t->state != 1)
		return;
	if (t->refs > 0)
		t->refs--;
	t->last_used_frame = s_frame;
	/* Garde la texture en VRAM en cache : evite le clignotement blanc
	 * si le meme modele ou un modele voisin est recharge peu apres. */
}

static int load_named_texture(uint32_t mission_index,
	const char *tex_name, int *out_slot)
{
	char asset_name[128];
	char full_path[256];
	uint8_t *file_data = NULL;
	size_t file_size = 0;
	int slot_index;
	LoadedTexture *t;
	Tex3DS_Texture imported;

	if (*out_slot >= 0 && (uint32_t)*out_slot < s_texture_cache_count
		&& s_texture_cache[*out_slot].state == 1)
		return *out_slot;

	if (!find_texture_asset_by_name(
		mission_index, tex_name, asset_name, sizeof(asset_name)))
	{
		if (strcmp(tex_name, "Hitman_Head_01") == 0)
			snprintf(asset_name, sizeof(asset_name), "ac4c9a27c774abaf2fca4169.t3x");
		else if (strcmp(tex_name, "Hitman_Openjacket") == 0)
			snprintf(asset_name, sizeof(asset_name), "d22eafd7574ab636fe95da46.t3x");
		else
			return -1;
	}

	snprintf(full_path, sizeof(full_path), "%s/tex/%s", DATA_ROOT, asset_name);
	if (!read_file(full_path, &file_data, &file_size) || file_size < 16)
		return -1;

	if (s_texture_cache_count >= MAX_TEXTURES)
	{
		free(file_data);
		return -1;
	}

	slot_index = (int)s_texture_cache_count++;
	t = &s_texture_cache[slot_index];
	memset(t, 0, sizeof(*t));

	imported = Tex3DS_TextureImport(file_data, file_size,
		&t->texture, NULL, false);
	free(file_data);

	if (!imported)
		return -1;
	Tex3DS_TextureFree(imported);

	C3D_TexSetFilter(&t->texture, GPU_LINEAR, GPU_LINEAR);
	C3D_TexSetFilterMipmap(&t->texture, GPU_LINEAR);
	C3D_TexSetWrap(&t->texture, GPU_REPEAT, GPU_REPEAT);
	t->state = 1;
	t->refs = 9999;
	t->last_used_frame = 0xFFFFFFFFu;
	*out_slot = slot_index;
	return slot_index;
}

static int load_hitman_model(void)
{
	char path[128];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t vertex_count, index_count, batch_count, index;
	uint32_t hitman_mission_index;
	size_t batch_offset, vertex_offset, index_offset;
	float pos_origin[3], pos_scale[3], uv_origin[2], uv_scale[2];

	if (s_hitman_model_loaded && s_hitman_model.vertices)
		return 1;

	snprintf(path, sizeof(path), "%s/mesh/C1_1/01514.c47m", DATA_ROOT);
	if (!read_file(path, &data, &size) || size < MODEL_HEADER_SIZE
		|| memcmp(data, "C47M", 4) != 0 || read_u16(data + 4) != 1)
		return 0;

	vertex_count = read_u32(data + 8);
	index_count = read_u32(data + 12);
	batch_count = read_u32(data + 16);
	if (!find_mission_index("C1_1", &hitman_mission_index))
	{
		free(data);
		return 0;
	}
	if (vertex_count == 0 || index_count == 0 || batch_count == 0)
	{
		free(data);
		return 0;
	}

	batch_offset = MODEL_HEADER_SIZE;
	vertex_offset = batch_offset + (size_t)batch_count * MODEL_BATCH_SIZE;
	index_offset = vertex_offset + (size_t)vertex_count * MODEL_VERTEX_SIZE;
	if (index_offset + (size_t)index_count * 2 > size)
	{
		free(data);
		return 0;
	}

	for (index = 0; index < 3; ++index)
	{
		pos_origin[index] = read_f32(data + 24 + index * 4);
		pos_scale[index] = read_f32(data + 36 + index * 4);
	}
	for (index = 0; index < 2; ++index)
	{
		uv_origin[index] = read_f32(data + 48 + index * 4);
		uv_scale[index] = read_f32(data + 56 + index * 4);
	}

	s_hitman_model.vertices = linearAlloc((size_t)vertex_count * sizeof(Vertex));
	s_hitman_model.indices = linearAlloc((size_t)index_count * sizeof(uint16_t));
	s_hitman_model.batches = calloc(batch_count, sizeof(DrawBatch));
	if (!s_hitman_model.vertices || !s_hitman_model.indices || !s_hitman_model.batches)
	{
		free(data);
		model_release(&s_hitman_model);
		memset(&s_hitman_model, 0, sizeof(s_hitman_model));
		s_hitman_head_slot = -1;
		s_hitman_suit_slot = -1;
		return 0;
	}

	for (index = 0; index < vertex_count; ++index)
	{
		const uint8_t *record = data + vertex_offset + index * MODEL_VERTEX_SIZE;
		Vertex *v = (Vertex *)s_hitman_model.vertices + index;
		uint32_t a;
		for (a = 0; a < 3; ++a)
		{
			int16_t q = (int16_t)read_u16(record + a * 2);
			v->position[a] = pos_origin[a] + q * pos_scale[a];
		}
		for (a = 0; a < 2; ++a)
		{
			uint16_t q = read_u16(record + 6 + a * 2);
			float uv = uv_origin[a] + q * uv_scale[a];
			v->texcoord[a] = sanitize_uv(uv);
			v->lightcoord[a] = 0.0f;
		}
		for (a = 0; a < 4; ++a)
			v->color[a] = 1.0f;
	}

	for (index = 0; index < index_count; ++index)
	{
		uint16_t vertex_index = read_u16(data + index_offset + index * 2);
		if (vertex_index >= vertex_count)
		{
			free(data);
			model_release(&s_hitman_model);
			memset(&s_hitman_model, 0, sizeof(s_hitman_model));
			s_hitman_head_slot = -1;
			s_hitman_suit_slot = -1;
			return 0;
		}
		((uint16_t *)s_hitman_model.indices)[index] = vertex_index;
	}

	s_hitman_model.vertex_count = vertex_count;
	s_hitman_model.index_count = index_count;
	s_hitman_model.batch_count = batch_count;

	for (index = 0; index < batch_count; ++index)
	{
		s_hitman_model.batches[index].texture_slot = -1;
		s_hitman_model.batches[index].light_texture_slot = -1;
	}

	load_named_texture(hitman_mission_index,
		"Hitman_Head_01", &s_hitman_head_slot);
	load_named_texture(hitman_mission_index,
		"Hitman_Openjacket", &s_hitman_suit_slot);

	for (index = 0; index < batch_count; ++index)
	{
		const uint8_t *record = data + batch_offset + index * MODEL_BATCH_SIZE;
		DrawBatch *b = &s_hitman_model.batches[index];
		b->texture_id = read_u32(record);
		b->light_texture_id = NO_TEXTURE;
		b->texture_kind = 1;
		b->first_index = read_u32(record + 8);
		b->index_count = read_u32(record + 12);
		b->first_vertex = read_u32(record + 16);
		b->face_flags = read_u32(record + 20);
		b->light_texture_slot = -1;

		if (b->first_index > index_count
			|| b->index_count > index_count - b->first_index
			|| b->index_count == 0 || b->index_count % 3 != 0)
		{
			free(data);
			model_release(&s_hitman_model);
			memset(&s_hitman_model, 0, sizeof(s_hitman_model));
			s_hitman_head_slot = -1;
			s_hitman_suit_slot = -1;
			return 0;
		}

		if (index == 0)
			b->texture_slot = s_hitman_head_slot;
		else if (index == 2)
			b->texture_slot = s_hitman_suit_slot;
		else
			b->texture_slot = -1;
	}

	GSPGPU_FlushDataCache(s_hitman_model.vertices,
		(size_t)vertex_count * sizeof(Vertex));
	GSPGPU_FlushDataCache(s_hitman_model.indices,
		(size_t)index_count * sizeof(uint16_t));

	free(data);
	s_hitman_model_loaded = 1;
	return 1;
}

static void model_release(Model *model)
{
	uint32_t b;
	if (model->batches)
	{
		for (b = 0; b < model->batch_count; ++b)
		{
			if (model->batches[b].texture_slot >= 0)
				texture_release(model->batches[b].texture_slot);
			if (model->batches[b].light_texture_slot >= 0)
				texture_release(model->batches[b].light_texture_slot);
		}
		free(model->batches);
	}
	if (model->vertices)
		linearFree(model->vertices);
	if (model->indices)
		linearFree(model->indices);
	if (model->loaded && s_models_loaded > 0)
		s_models_loaded--;
	memset(model, 0, sizeof(*model));
}

/* 1 = ok, 0 = echec permanent, -1 = memoire insuffisante (reessayer) */
static int model_load(uint32_t mission_index, uint32_t model_id, Model *out_model)
{
	char path[128];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t vertex_count;
	uint32_t index_count;
	uint32_t batch_count;
	size_t batch_offset;
	size_t vertex_offset;
	size_t index_offset;
	uint32_t index;
	float position_origin[3];
	float position_scale[3];
	float uv_origin[2];
	float uv_scale[2];
	float light_uv_origin[2];
	float light_uv_scale[2];
	int result = 0;

	if (out_model->loaded)
		return 1;

	snprintf(path, sizeof(path), "%s/mesh/%s/%05lu.c47m", DATA_ROOT, s_mission_name, (unsigned long)model_id);
	if (!read_file(path, &data, &size) || size < MODEL_HEADER_SIZE
		|| memcmp(data, "C47M", 4) != 0 || read_u16(data + 4) != 1
		|| read_u16(data + 6) != MODEL_HEADER_SIZE)
		goto fail;

	vertex_count = read_u32(data + 8);
	index_count = read_u32(data + 12);
	batch_count = read_u32(data + 16);
	if (vertex_count == 0 || index_count == 0 || batch_count == 0
		|| vertex_count > 65535 || batch_count > 4096)
		goto fail;

	batch_offset = MODEL_HEADER_SIZE;
	vertex_offset = batch_offset + (size_t)batch_count * MODEL_BATCH_SIZE;
	index_offset = vertex_offset + (size_t)vertex_count * MODEL_VERTEX_SIZE;
	if (index_offset > size || (size_t)index_count > (size - index_offset) / 2
		|| index_offset + (size_t)index_count * 2 != size)
		goto fail;

	for (index = 0; index < 3; ++index)
	{
		position_origin[index] = read_f32(data + 24 + index * 4);
		position_scale[index] = read_f32(data + 36 + index * 4);
	}
	for (index = 0; index < 2; ++index)
	{
		uv_origin[index] = read_f32(data + 48 + index * 4);
		uv_scale[index] = read_f32(data + 56 + index * 4);
		light_uv_origin[index] = read_f32(data + 64 + index * 4);
		light_uv_scale[index] = read_f32(data + 72 + index * 4);
	}

	out_model->vertices = linearAlloc((size_t)vertex_count * sizeof(Vertex));
	out_model->indices = linearAlloc((size_t)index_count * sizeof(uint16_t));
	out_model->batches = calloc(batch_count, sizeof(DrawBatch));
	if (!out_model->vertices || !out_model->indices || !out_model->batches)
	{
		result = -1; /* manque de memoire : on reessaiera apres eviction */
		goto fail;
	}

	/* Tous les slots a -1 AVANT toute chose (calloc met 0 = slot valide !) */
	out_model->batch_count = batch_count;
	for (index = 0; index < batch_count; ++index)
	{
		out_model->batches[index].texture_slot = -1;
		out_model->batches[index].light_texture_slot = -1;
	}

	for (index = 0; index < vertex_count; ++index)
	{
		const uint8_t *record = data + vertex_offset + index * MODEL_VERTEX_SIZE;
		Vertex *vertex = (Vertex *)out_model->vertices + index;
		uint32_t axis;

		for (axis = 0; axis < 3; ++axis)
		{
			int16_t quantized = (int16_t)read_u16(record + axis * 2);
			vertex->position[axis] = position_origin[axis] + quantized * position_scale[axis];
		}
		for (axis = 0; axis < 2; ++axis)
		{
			uint16_t quantized = read_u16(record + 6 + axis * 2);
			float uv = uv_origin[axis] + quantized * uv_scale[axis];
			uv = sanitize_uv(uv);
#if TEXTURE_FLIP_V
			if (axis == 1)
				uv = 1.0f - uv;
#endif
			vertex->texcoord[axis] = uv;
		}
		for (axis = 0; axis < 2; ++axis)
		{
			float uv = light_uv_origin[axis]
				+ read_u16(record + 10 + axis * 2) * light_uv_scale[axis];
			uv = sanitize_uv(uv);
#if TEXTURE_FLIP_V
			if (axis == 1)
				uv = 1.0f - uv;
#endif
			vertex->lightcoord[axis] = uv;
		}
		for (axis = 0; axis < 4; ++axis)
			vertex->color[axis] = record[14 + axis] / 255.0f;
	}

	for (index = 0; index < index_count; ++index)
	{
		uint16_t vertex_index = read_u16(data + index_offset + index * 2);
		if (vertex_index >= vertex_count)
			goto fail;
		((uint16_t *)out_model->indices)[index] = vertex_index;
	}

	out_model->vertex_count = vertex_count;
	out_model->index_count = index_count;

	for (index = 0; index < batch_count; ++index)
	{
		const uint8_t *record = data + batch_offset + index * MODEL_BATCH_SIZE;
		DrawBatch *batch = &out_model->batches[index];

		batch->texture_id = read_u32(record);
		batch->light_texture_id = read_u32(record + 4);
		batch->texture_kind = 1;
		batch->first_index = read_u32(record + 8);
		batch->index_count = read_u32(record + 12);
		batch->first_vertex = read_u32(record + 16);
		batch->face_flags = read_u32(record + 20);
		batch->texture_slot = -1;
		batch->light_texture_slot = -1;

		if (batch->first_index > index_count
			|| batch->index_count > index_count - batch->first_index
			|| batch->index_count == 0 || batch->index_count % 3 != 0)
			goto fail;

		{
			int transient = 0;
			int slot = -1;
			int use_light_uv_as_base = 0;

			if (batch->texture_id != NO_TEXTURE)
			{
				slot = get_texture_slot(
					mission_index, batch->texture_id, 1, &transient);
				if (slot < 0 && !transient)
				{
					slot = get_texture_slot(
						mission_index, batch->texture_id, 2, &transient);
					use_light_uv_as_base = slot >= 0;
				}
				if (slot < 0 && !transient
					&& batch->light_texture_id != NO_TEXTURE)
				{
					slot = get_texture_slot(
						mission_index, batch->light_texture_id, 2, &transient);
					use_light_uv_as_base = slot >= 0;
				}
			}
			else if (batch->light_texture_id != NO_TEXTURE)
			{
				slot = get_texture_slot(
					mission_index, batch->light_texture_id, 2, &transient);
				if (slot < 0 && !transient)
					slot = get_texture_slot(
						mission_index, batch->light_texture_id, 1, &transient);
				use_light_uv_as_base = 1;
			}

			if (transient)
			{
				result = -1;
				goto fail;
			}
			batch->texture_kind = use_light_uv_as_base ? 2 : 1;
			batch->texture_slot = slot;

			if (slot >= 0 && batch->light_texture_id != NO_TEXTURE
				&& !use_light_uv_as_base)
			{
				batch->light_texture_slot = get_texture_slot(
					mission_index, batch->light_texture_id, 2, &transient);
				if (transient)
				{
					result = -1;
					goto fail;
				}
			}

			if (use_light_uv_as_base && slot >= 0)
			{
				uint32_t vend = vertex_count;
				uint32_t vi;
				if (index + 1 < batch_count)
					vend = read_u32(data + batch_offset
						+ (size_t)(index + 1) * MODEL_BATCH_SIZE + 16);
				if (batch->first_vertex < vend && vend <= vertex_count)
				{
					for (vi = batch->first_vertex; vi < vend; ++vi)
					{
						Vertex *vtx = (Vertex *)out_model->vertices + vi;
						vtx->texcoord[0] = vtx->lightcoord[0];
						vtx->texcoord[1] = vtx->lightcoord[1];
					}
				}
			}
		}
	}

	/* IMPORTANT : le GPU lit la memoire lineaire par DMA, il faut vider le cache CPU */
	GSPGPU_FlushDataCache(out_model->vertices, (size_t)vertex_count * sizeof(Vertex));
	GSPGPU_FlushDataCache(out_model->indices, (size_t)index_count * sizeof(uint16_t));

	out_model->loaded = 1;
	s_models_loaded++;
	free(data);
	return 1;

fail:
	model_release(out_model);
	free(data);
	return result;
}

/* Charge un modele en gerant les etats echec / reessai */
static int model_try_load(uint32_t model_id)
{
	Model *model = &s_models[model_id];
	int r = model_load(s_mission_index, model_id, model);
	if (r == 1)
		return 1;
	if (r == 0)
	{
		model->failed = 1;
		s_models_failed++;
		log_failure("modele %lu: invalide ou absent (ignore) %lu", model_id, 0);
	}
	else
	{
		model->retry_frame = s_frame + 90; /* ~1.5 s plus tard */
		evict_far_models(8); /* libere (et defragmente) la memoire GPU */
	}
	return 0;
}

static int is_secondary_lod(const char *name)
{
	char lower[128];
	size_t len;
	size_t i;
	if (!name || !*name)
		return 0;
	len = strlen(name);
	if (len >= sizeof(lower))
		len = sizeof(lower) - 1;
	for (i = 0; i < len; ++i)
	{
		char c = name[i];
		lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
	}
	lower[len] = '\0';

	if (strstr(lower, "superfarlod"))
		return 1;
	if (strstr(lower, "lowestdetail") || strstr(lower, "lowdetail"))
		return 1;
	if (strstr(lower, "loda01") || strstr(lower, "loda02") || strstr(lower, "loda03"))
		return 1;
	if (strstr(lower, "lodb01") || strstr(lower, "lodb02"))
		return 1;
	if (strstr(lower, "lodc01") || strstr(lower, "lodc02"))
		return 1;
	if (strstr(lower, "lodd01") || strstr(lower, "lodd02"))
		return 1;
	if (strstr(lower, "lode01") || strstr(lower, "lode02"))
		return 1;

	return 0;
}

/* Filtre les volumes d'aide, boites d'editeur et marqueurs invisibles
 * qui apparaissent sinon sous forme de murs blancs ou boites flottantes. */
static int is_helper_or_editor_object(const char *name, uint32_t type)
{
	char lower[128];
	size_t len;
	size_t i;
	if (!name || !*name)
		return 0;

	/* Type 28 = InsideBound (toujours un volume d'aide invisible) */
	if (type == 28)
		return 1;

	len = strlen(name);
	if (len >= sizeof(lower))
		len = sizeof(lower) - 1;
	for (i = 0; i < len; ++i)
	{
		char c = name[i];
		lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
	}
	lower[len] = '\0';

	/* Les corps de personnages (Characters/.../Ground) NE doivent PAS etre caches ! */
	if (strstr(lower, "characters"))
	{
		/* Mais on cache leurs boites de selection de vetements / collision (les "boules") */
		if (strstr(lower, "clothbox") || strstr(lower, "cloth_selector"))
			return 1;
		return 0;
	}

#if HIDE_HELPER_TYPES
	if (type == 22)
		return 1;
#endif

	/* Boites d'editeur, cameras statiques et triggers (qui faisaient des murs blancs) */
	if (strstr(lower, "clothbox") || strstr(lower, "cloth_selector"))
		return 1;
	if (strstr(lower, "posbox") || strstr(lower, "staticcam") || strstr(lower, "activatebox"))
		return 1;
	if (strstr(lower, "sound") || strstr(lower, "musiccontrol"))
		return 1;
	if (strstr(lower, "arrow") || strstr(lower, "t1guide"))
		return 1;
	if (strstr(lower, "soundstreet") || strstr(lower, "soundambience") || strstr(lower, "soundenvironment"))
		return 1;
	if (strstr(lower, "insidebound"))
		return 1;
	if (strstr(lower, "actionframe") || strstr(lower, "actiongroup") || strstr(lower, "armorbar"))
		return 1;

	return 0;
}

static int is_non_solid_background(const char *name)
{
	char lower[128];
	size_t len;
	size_t i;
	if (!name || !*name)
		return 0;

	len = strlen(name);
	if (len >= sizeof(lower))
		len = sizeof(lower) - 1;
	for (i = 0; i < len; ++i)
	{
		char c = name[i];
		lower[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
	}
	lower[len] = '\0';

	return strstr(lower, "backdrop") != NULL
		|| strstr(lower, "/sky") != NULL
		|| strstr(lower, "/cloud") != NULL;
}

static void player_update_matrix(SceneObject *obj, float x, float y, float z, float yaw)
{
	float cy = cosf(yaw);
	float sy = sinf(yaw);

	C3D_Mtx *wm = &obj->world_matrix;

	/* Citro3D wm->m stores WZYX: row0=w,z,y,x */
	wm->m[0 * 4 + 3] = cy;
	wm->m[0 * 4 + 2] = 0.0f;
	wm->m[0 * 4 + 1] = sy;
	wm->m[0 * 4 + 0] = x;

	wm->m[1 * 4 + 3] = 0.0f;
	wm->m[1 * 4 + 2] = 1.0f;
	wm->m[1 * 4 + 1] = 0.0f;
	wm->m[1 * 4 + 0] = y;

	wm->m[2 * 4 + 3] = -sy;
	wm->m[2 * 4 + 2] = 0.0f;
	wm->m[2 * 4 + 1] = cy;
	wm->m[2 * 4 + 0] = z;

	wm->m[3 * 4 + 3] = 0.0f;
	wm->m[3 * 4 + 2] = 0.0f;
	wm->m[3 * 4 + 1] = 0.0f;
	wm->m[3 * 4 + 0] = 1.0f;

	obj->position[0] = x;
	obj->position[1] = y;
	obj->position[2] = z;
	obj->center[0] = x;
	obj->center[1] = y + 90.0f;
	obj->center[2] = z;
	obj->radius = 120.0f;
}

static void player_apply_procedural_motion(SceneObject *obj)
{
	float bob = 0.0f;
	float sway = 0.0f;
	float tilt = 0.0f;

	if (s_player.animation_state == ANIMATION_WALK)
	{
		bob = sinf(s_player.animation_time * 9.0f) * 5.0f;
		sway = sinf(s_player.animation_time * 9.0f + 1.5707963f) * 0.025f;
	}
	else if (s_player.animation_state == ANIMATION_RUN)
	{
		bob = sinf(s_player.animation_time * 13.0f) * 9.0f;
		sway = sinf(s_player.animation_time * 13.0f + 1.5707963f) * 0.045f;
	}
	else if (s_player.animation_state == ANIMATION_JUMP)
	{
		tilt = -0.12f;
	}
	else if (s_player.animation_state == ANIMATION_ATTACK)
	{
		float attack_phase = s_player.attack_timer;
		tilt = sinf(fminf(1.0f, attack_phase) * 3.14159265f) * 0.18f;
		sway = -tilt;
	}

	obj->position[1] += bob;
	obj->center[1] += bob;
	{
		C3D_Mtx *wm = &obj->world_matrix;
		float cy = cosf(s_player.yaw);
		float sy = sinf(s_player.yaw);
		float ct = cosf(tilt);
		float st = sinf(tilt);
		float cs = cosf(sway);
		float ss = sinf(sway);
		wm->m[0 * 4 + 3] = cy * ct;
		wm->m[0 * 4 + 2] = -sy * ss;
		wm->m[0 * 4 + 1] = sy * ct;
		wm->m[0 * 4 + 0] = s_player.position[0];
		wm->m[1 * 4 + 3] = st * ss;
		wm->m[1 * 4 + 2] = cs;
		wm->m[1 * 4 + 1] = -st * cy;
		wm->m[1 * 4 + 0] = s_player.position[1] + bob;
		wm->m[2 * 4 + 3] = -sy * ct;
		wm->m[2 * 4 + 2] = cy * ss;
		wm->m[2 * 4 + 1] = cy * ct;
		wm->m[2 * 4 + 0] = s_player.position[2];
	}
}

#define MAX_CLIMB_SLOPE_NY 0.65f /* Pente max franchissable (~49 deg) */

static inline void transform_point(const SceneObject *obj, const float local[3], float world[3])
{
	const C3D_Mtx *wm = &obj->world_matrix;
	world[0] = local[0] * wm->m[0 * 4 + 3] + local[1] * wm->m[0 * 4 + 2] + local[2] * wm->m[0 * 4 + 1] + wm->m[0 * 4 + 0];
	world[1] = local[0] * wm->m[1 * 4 + 3] + local[1] * wm->m[1 * 4 + 2] + local[2] * wm->m[1 * 4 + 1] + wm->m[1 * 4 + 0];
	world[2] = local[0] * wm->m[2 * 4 + 3] + local[1] * wm->m[2 * 4 + 2] + local[2] * wm->m[2 * 4 + 1] + wm->m[2 * 4 + 0];
}

static inline int point_in_triangle_2d(float px, float pz,
	float x0, float z0, float x1, float z1, float x2, float z2,
	float *out_u, float *out_v, float *out_w)
{
	float c0 = (x1 - x0) * (pz - z0) - (z1 - z0) * (px - x0);
	float c1 = (x2 - x1) * (pz - z1) - (z2 - z1) * (px - x1);
	float c2 = (x0 - x2) * (pz - z2) - (z0 - z2) * (px - x2);

	if ((c0 >= -0.05f && c1 >= -0.05f && c2 >= -0.05f) ||
	    (c0 <= 0.05f && c1 <= 0.05f && c2 <= 0.05f))
	{
		float area = c0 + c1 + c2;
		if (fabsf(area) > 1e-5f)
		{
			*out_u = c1 / area;
			*out_v = c2 / area;
			*out_w = c0 / area;
			return 1;
		}
	}
	return 0;
}

/*
 * Calcule avec precision le sol sous (x, z), la normale de la pente,
 * et detecte si le joueur est contre une echelle.
 */
static int ground_height_ex(float x, float y, float z, float *out_height,
	float *out_nx, float *out_ny, float *out_nz, int *out_near_ladder, const SceneObject **out_ladder_obj)
{
	uint32_t i;
	int found = 0;
	float best_height = -1.0e9f;
	float best_nx = 0.0f;
	float best_ny = 1.0f;
	float best_nz = 0.0f;

	if (out_near_ladder) *out_near_ladder = 0;
	if (out_ladder_obj) *out_ladder_obj = NULL;

	for (i = 0; i < s_scene_object_count; ++i)
	{
		const SceneObject *obj = &s_scene_objects[i];
		const Model *model;
		float top;

		if (obj->model_id == s_player.model_id || obj->collision_disabled || obj->is_hidden)
			continue;

		/* Echelle detectee */
		if (obj->is_ladder)
		{
			if (x >= obj->bounds[0] - 50.0f && x <= obj->bounds[3] + 50.0f
				&& z >= obj->bounds[2] - 50.0f && z <= obj->bounds[5] + 50.0f
				&& y >= obj->bounds[1] - 40.0f && y <= obj->bounds[4] + 40.0f)
			{
				if (out_near_ladder) *out_near_ladder = 1;
				if (out_ladder_obj) *out_ladder_obj = obj;
			}
		}

		/* Filtre AABB 2D horizontal */
		if (x < obj->bounds[0] - 15.0f || x > obj->bounds[3] + 15.0f
			|| z < obj->bounds[2] - 15.0f || z > obj->bounds[5] + 15.0f)
			continue;

		top = obj->bounds[4];
		if (top > y + STEP_UP + 20.0f && obj->bounds[1] > y + STEP_UP)
			continue;

		/* Test des triangles reels du maillage */
		if (obj->model_id < MAX_MODELS)
		{
			model = &s_models[obj->model_id];
			if (model->loaded && model->vertices && model->indices && model->index_count >= 3)
			{
				const Vertex *verts = (const Vertex *)model->vertices;
				const uint16_t *indices = (const uint16_t *)model->indices;
				uint32_t t;

				for (t = 0; t + 2 < model->index_count; t += 3)
				{
					uint16_t i0 = indices[t];
					uint16_t i1 = indices[t + 1];
					uint16_t i2 = indices[t + 2];
					float v0[3], v1[3], v2[3];
					float min_tx, max_tx, min_tz, max_tz;
					float u, v, w, tri_y;

					if (i0 >= model->vertex_count || i1 >= model->vertex_count || i2 >= model->vertex_count)
						continue;

					transform_point(obj, verts[i0].position, v0);
					transform_point(obj, verts[i1].position, v1);
					transform_point(obj, verts[i2].position, v2);

					min_tx = fminf(v0[0], fminf(v1[0], v2[0])) - 1.0f;
					max_tx = fmaxf(v0[0], fmaxf(v1[0], v2[0])) + 1.0f;
					if (x < min_tx || x > max_tx) continue;

					min_tz = fminf(v0[2], fminf(v1[2], v2[2])) - 1.0f;
					max_tz = fmaxf(v0[2], fmaxf(v1[2], v2[2])) + 1.0f;
					if (z < min_tz || z > max_tz) continue;

					if (point_in_triangle_2d(x, z, v0[0], v0[2], v1[0], v1[2], v2[0], v2[2], &u, &v, &w))
					{
						tri_y = u * v0[1] + v * v1[1] + w * v2[1];
						if (tri_y <= y + STEP_UP + 2.0f && tri_y > best_height)
						{
							float e1x = v1[0] - v0[0], e1y = v1[1] - v0[1], e1z = v1[2] - v0[2];
							float e2x = v2[0] - v0[0], e2y = v2[1] - v0[1], e2z = v2[2] - v0[2];
							float nx = e1y * e2z - e1z * e2y;
							float ny = e1z * e2x - e1x * e2z;
							float nz = e1x * e2y - e1y * e2x;
							float len;

							if (ny < 0.0f)
							{
								nx = -nx; ny = -ny; nz = -nz;
							}
							len = sqrtf(nx * nx + ny * ny + nz * nz);
							if (len > 1e-5f)
							{
								nx /= len; ny /= len; nz /= len;
							}
							else
							{
								nx = 0.0f; ny = 1.0f; nz = 0.0f;
							}

							best_height = tri_y;
							best_nx = nx;
							best_ny = ny;
							best_nz = nz;
							found = 1;
						}
					}
				}
				if (found && best_height > top - 20.0f)
					continue;
			}
		}

		/* Repli : sommet AABB si pas de triangles */
		if (top <= y + STEP_UP && top > best_height)
		{
			if (x >= obj->bounds[0] && x <= obj->bounds[3]
				&& z >= obj->bounds[2] && z <= obj->bounds[5])
			{
				best_height = top;
				best_nx = 0.0f;
				best_ny = 1.0f;
				best_nz = 0.0f;
				found = 1;
			}
		}
	}

	if (found)
	{
		*out_height = best_height;
		if (out_nx) *out_nx = best_nx;
		if (out_ny) *out_ny = best_ny;
		if (out_nz) *out_nz = best_nz;
	}
	return found;
}

static int ground_height(float x, float y, float z, float *out_height)
{
	return ground_height_ex(x, y, z, out_height, NULL, NULL, NULL, NULL, NULL);
}

/* Collision horizontale : ignore marches franchissables et echelles */
static int check_player_collision(float x, float y, float z, float radius)
{
	uint32_t i;
	for (i = 0; i < s_scene_object_count; ++i)
	{
		const SceneObject *obj = &s_scene_objects[i];
		if (obj->model_id == s_player.model_id || obj->model_id == NO_MODEL
			|| obj->collision_disabled || obj->is_hidden)
			continue;

		if (obj->is_ladder)
			continue;

		if (obj->bounds[4] <= y + STEP_UP)
			continue;

		if (obj->bounds[1] >= y + 175.0f)
			continue;

		if (x + radius >= obj->bounds[0] && x - radius <= obj->bounds[3] &&
			z + radius >= obj->bounds[2] && z - radius <= obj->bounds[5])
		{
			return 1;
		}
	}
	return 0;
}

/*
 * Verifie si le deplacement vers (tx, tz) est possible physiquement :
 * - Pas de mur solide
 * - Marche <= STEP_UP franchissable (escaliers)
 * - Pente praticable (pente > 49 deg refusee si montée)
 */
static int can_move_to(float cur_x, float cur_y, float cur_z,
	float target_x, float target_z, float *out_new_y)
{
	float ground;
	float nx, ny, nz;
	int near_ladder;
	(void)cur_x;
	(void)cur_z;

	if (check_player_collision(target_x, cur_y, target_z, 30.0f))
		return 0;

	if (out_new_y)
		*out_new_y = cur_y;

	if (ground_height_ex(target_x, cur_y, target_z, &ground, &nx, &ny, &nz, &near_ladder, NULL))
	{
		float dy = ground - cur_y;

		/* Si le deplacement grimpe */
		if (dy > 0.5f)
		{
			/* Escaliers et marches */
			if (dy > STEP_UP)
				return 0;

			/* Pente trop raide : impossible a monter (glissera au lieu de monter) */
			if (ny < MAX_CLIMB_SLOPE_NY)
				return 0;
		}

		if (out_new_y)
			*out_new_y = ground;
		return 1;
	}

	return 1;
}

static void player_move_horizontal(float dx, float dz)
{
	float distance = fmaxf(fabsf(dx), fabsf(dz));
	int steps = (int)ceilf(distance / PLAYER_MOVE_SUBSTEP);
	int step;

	if (steps < 1)
		return;

	dx /= (float)steps;
	dz /= (float)steps;

	for (step = 0; step < steps; ++step)
	{
		float new_y;
		float target_x = s_player.position[0] + dx;
		float target_z = s_player.position[2] + dz;

		if (can_move_to(s_player.position[0], s_player.position[1],
			s_player.position[2], target_x, s_player.position[2], &new_y))
		{
			s_player.position[0] = target_x;
			if (new_y > s_player.position[1]
				&& new_y <= s_player.position[1] + STEP_UP)
				s_player.position[1] = new_y + PLAYER_GROUND_CLEARANCE;
		}

		target_z = s_player.position[2] + dz;
		if (can_move_to(s_player.position[0], s_player.position[1],
			s_player.position[2], s_player.position[0], target_z, &new_y))
		{
			s_player.position[2] = target_z;
			if (new_y > s_player.position[1]
				&& new_y <= s_player.position[1] + STEP_UP)
				s_player.position[1] = new_y + PLAYER_GROUND_CLEARANCE;
		}
	}
}

static void player_update_vertical(float dt)
{
	float ground;
	float nx, ny, nz;
	int near_ladder;

	if (s_player.is_climbing)
		return;

	if (!ground_height_ex(s_player.position[0], s_player.position[1],
		s_player.position[2], &ground, &nx, &ny, &nz, &near_ladder, NULL))
	{
		s_player.vy -= GRAVITY * dt;
		s_player.position[1] += s_player.vy * dt;
		return;
	}

	s_player.ground_ny = ny;
	s_player.on_steep_slope = (ny < MAX_CLIMB_SLOPE_NY);

	if (s_player.vy > 0.0f
		|| s_player.position[1] > ground + PLAYER_GROUND_CLEARANCE + 1.0f)
	{
		/* Chute libre / Saut */
		s_player.vy -= GRAVITY * dt;
		s_player.position[1] += s_player.vy * dt;
		if (s_player.position[1] <= ground + PLAYER_GROUND_CLEARANCE)
		{
			s_player.position[1] = ground + PLAYER_GROUND_CLEARANCE;
			s_player.vy = 0.0f;
		}
	}
	else
	{
		s_player.vy = 0.0f;
		s_player.position[1] = ground + PLAYER_GROUND_CLEARANCE;

		/* Glissade physique le long des pentes trop raides (> 49 deg) */
		if (s_player.on_steep_slope && ny >= 0.15f)
		{
			float slide_factor = (1.0f - ny) * 450.0f * dt;
			float stx = s_player.position[0] + nx * slide_factor;
			float stz = s_player.position[2] + nz * slide_factor;
			if (!check_player_collision(stx, s_player.position[1], stz, 28.0f))
			{
				s_player.position[0] = stx;
				s_player.position[2] = stz;
			}
		}
	}
}

static int player_is_grounded(void)
{
	float ground;
	return s_player.vy <= 0.0f && !s_player.is_climbing
		&& ground_height(s_player.position[0], s_player.position[1],
			s_player.position[2], &ground)
		&& s_player.position[1] <= ground + PLAYER_GROUND_CLEARANCE + 1.0f;
}

/*
 * Charge jusqu'a max_loads modeles, les plus proches du point de reference d'abord.
 */
static void stream_models(int max_loads, float radius)
{
	int n;
	float radius_sq = radius * radius;

	for (n = 0; n < max_loads; ++n)
	{
		uint32_t i;
		uint32_t best_model = NO_MODEL;
		float best_dist = radius_sq;

		for (i = 0; i < s_scene_object_count; ++i)
		{
			const SceneObject *obj = &s_scene_objects[i];
			uint32_t mid = obj->model_id;
			float dx, dy, dz, d;
			const Model *m;

			if (mid >= MAX_MODELS)
				continue;
			m = &s_models[mid];
			if (m->loaded || m->failed || s_frame < m->retry_frame)
				continue;

			dx = obj->center[0] - s_camera.position[0];
			dy = obj->center[1] - s_camera.position[1];
			dz = obj->center[2] - s_camera.position[2];
			d = dx * dx + dy * dy + dz * dz;
			if (d <= best_dist)
			{
				best_dist = d;
				best_model = mid;
			}
		}

		if (best_model == NO_MODEL)
			break;
		model_try_load(best_model);
	}
}

/* Libere les modeles qui ne sont plus utiles (loin de la camera) quand la memoire manque */
static void evict_far_models(int max_unloads)
{
	static uint8_t needed[MAX_MODELS];
	uint32_t i;
	float keep = s_view_dist * 1.25f;
	float keep_sq = keep * keep;
	int freed = 0;

	memset(needed, 0, sizeof(needed));
	for (i = 0; i < s_scene_object_count; ++i)
	{
		const SceneObject *obj = &s_scene_objects[i];
		float dx, dy, dz;
		if (obj->model_id >= MAX_MODELS)
			continue;
		dx = obj->center[0] - s_camera.position[0];
		dy = obj->center[1] - s_camera.position[1];
		dz = obj->center[2] - s_camera.position[2];
		if (dx * dx + dy * dy + dz * dz <= keep_sq)
			needed[obj->model_id] = 1;
	}

	for (i = 0; i < MAX_MODELS && freed < max_unloads; ++i)
	{
		if (s_models[i].loaded && !needed[i] && i != s_player.model_id)
		{
			model_release(&s_models[i]);
			freed++;
		}
	}
}

static void frame_cutscene_preview(void)
{
	float mins[3] = {0.0f, 0.0f, 0.0f};
	float maxs[3] = {0.0f, 0.0f, 0.0f};
	float center[3];
	float half_width;
	float half_height;
	float half_depth;
	float distance;
	uint32_t i;
	uint32_t axis;
	int have_bounds = 0;
	const float tan_half_fov = 0.57735f;

	for (i = 0; i < s_scene_object_count; ++i)
	{
		const SceneObject *obj = &s_scene_objects[i];
		if (obj->model_id >= MAX_MODELS)
			continue;
		if (!have_bounds)
		{
			for (axis = 0; axis < 3; ++axis)
			{
				mins[axis] = obj->bounds[axis];
				maxs[axis] = obj->bounds[axis + 3];
			}
			have_bounds = 1;
			continue;
		}
		for (axis = 0; axis < 3; ++axis)
		{
			if (obj->bounds[axis] < mins[axis])
				mins[axis] = obj->bounds[axis];
			if (obj->bounds[axis + 3] > maxs[axis])
				maxs[axis] = obj->bounds[axis + 3];
		}
	}

	if (!have_bounds)
		return;

	for (axis = 0; axis < 3; ++axis)
		center[axis] = (mins[axis] + maxs[axis]) * 0.5f;
	half_width = (maxs[0] - mins[0]) * 0.5f;
	half_height = (maxs[1] - mins[1]) * 0.5f;
	half_depth = (maxs[2] - mins[2]) * 0.5f;
	distance = fmaxf(
		half_width / (tan_half_fov * C3D_AspectRatioTop),
		half_height / tan_half_fov);
	distance = fmaxf(distance, half_depth) + 100.0f;
	if (distance > s_view_dist)
		distance = s_view_dist;

	s_camera.position[0] = center[0];
	s_camera.position[1] = center[1];
	s_camera.position[2] = center[2] + distance;
	s_camera.yaw = 3.14159265f;
	s_camera.pitch = 0.0f;
	s_cutscene_center[0] = center[0];
	s_cutscene_center[1] = center[1];
	s_cutscene_center[2] = center[2];
	s_cutscene_distance = distance;
	s_cutscene_time = 0.0f;
}

static void update_cutscene(float delta_seconds)
{
	float angle;

	s_cutscene_time += delta_seconds;
	if (s_cutscene_distance <= 0.0f)
		return;
	angle = 3.14159265f + sinf(s_cutscene_time * 0.12f) * 0.35f;
	s_camera.position[0] = s_cutscene_center[0]
		+ sinf(angle) * s_cutscene_distance;
	s_camera.position[1] = s_cutscene_center[1]
		+ 100.0f + sinf(s_cutscene_time * 0.25f) * 80.0f;
	s_camera.position[2] = s_cutscene_center[2]
		+ cosf(angle) * s_cutscene_distance;
	s_camera.yaw = angle;
	s_camera.pitch = -0.08f;
}

static int scene_load(void)
{
	char path[128];
	uint8_t *data = NULL;
	size_t size = 0;
	uint32_t object_count;
	uint32_t object_offset;
	uint32_t string_offset;
	uint32_t string_size;
	uint32_t index;
	int has_interface_camera = 0;

	s_target_scene_object = -1;
	s_exit_trigger_valid = 0;
	s_mission_target_alive = 1;
	s_mission_complete = 0;
	s_mission_failed = 0;
	s_player_health = 100.0f;
	s_mission_message[0] = '\0';
	s_inventory_keys = 0;
	s_inventory_medkits = 0;
	s_weapon_equipped = 0;
	s_weapon_ammo = 0;
	interpret_mission_scripts(s_mission_name);
	load_mission_audio(s_mission_name);

	if (!find_mission_index(s_mission_name, &s_mission_index))
	{
		snprintf(s_error, sizeof(s_error), "Mission %s introuvable dans index.bin", s_mission_name);
		log_message(s_error);
		return 0;
	}

	snprintf(path, sizeof(path), "%s/scene/%s.c47s", DATA_ROOT, s_mission_name);
	if (!read_file(path, &data, &size) || size < 56
		|| memcmp(data, "C47S", 4) != 0 || read_u16(data + 4) != 1)
	{
		snprintf(s_error, sizeof(s_error), "Scene %s.c47s introuvable ou invalide", s_mission_name);
		log_message(s_error);
		free(data);
		return 0;
	}

	object_count = read_u32(data + 8);
	object_offset = read_u32(data + 32);
	string_offset = read_u32(data + 44);
	string_size = read_u32(data + 48);

	/* Verification des bornes pour ne jamais lire hors du fichier */
	if (object_offset > size || object_count > (size - object_offset) / 120
		|| string_offset > size || string_size > size - string_offset)
	{
		snprintf(s_error, sizeof(s_error), "Scene %s.c47s corrompue", s_mission_name);
		log_message(s_error);
		free(data);
		return 0;
	}

	s_scene_object_count = 0;
	s_player.scene_obj_index = -1;
	uint32_t detected_player_model = NO_MODEL;

	for (index = 0; index < object_count && s_scene_object_count < MAX_SCENE_OBJECTS; ++index)
	{
		const uint8_t *record = data + object_offset + index * 120;
		uint32_t model_id = read_u32(record + 12);
		uint32_t name_offset = read_u32(record + 20);
		uint32_t scene_flags = read_u32(record + 24);
		char obj_name[128];
		float matrix[16];
		SceneObject *obj;
		uint32_t k;
		int is_hero_candidate = 0;
		int is_character = 0;
		int is_guard = 0;
		int is_target = 0;
		int interaction_type = INTERACTION_NONE;
		int interaction_variant = 0;

		obj_name[0] = '\0';
		if (read_string(data + string_offset, string_size,
			name_offset, obj_name, sizeof(obj_name)))
		{
			char lower_hero[128];
			size_t hlen = strlen(obj_name);
			size_t hi;
			if (hlen >= sizeof(lower_hero))
				hlen = sizeof(lower_hero) - 1;
			for (hi = 0; hi < hlen; ++hi)
				lower_hero[hi] = (obj_name[hi] >= 'A' && obj_name[hi] <= 'Z') ? (char)(obj_name[hi] + 32) : obj_name[hi];
			lower_hero[hlen] = '\0';

			if (s_frontend_scene && s_frontend_state_id != UINT32_MAX
				&& (scene_flags >> 1) != 0
				&& (scene_flags >> 1) != s_frontend_state_id)
				continue;
			if (s_frontend_scene && strstr(lower_hero, "camera")
				&& !has_interface_camera)
			{
				for (k = 0; k < 16; ++k)
					matrix[k] = read_f32(record + 32 + k * 4);
				s_camera.position[0] = matrix[12];
				s_camera.position[1] = matrix[13];
				s_camera.position[2] = matrix[14];
				s_camera.yaw = atan2f(matrix[8], matrix[10]);
				s_camera.pitch = asinf(fmaxf(-1.0f,
					fminf(1.0f, matrix[9])));
				has_interface_camera = 1;
			}

			if (is_secondary_lod(obj_name))
				continue;
			if (is_helper_or_editor_object(obj_name, read_u32(record + 4)))
				continue;

			if (!s_frontend_scene
				&& (strstr(lower_hero, "hero/ground")
					|| strstr(lower_hero, "characters/hero")))
				is_hero_candidate = 1;

			is_character = strstr(lower_hero, "characters/") != NULL
				&& strstr(lower_hero, "/ground") != NULL;
			is_target = strstr(lower_hero, "reddragon_chiefnegotiator") != NULL;
			is_guard = is_character && !is_hero_candidate && !is_target;
			if (strstr(lower_hero, "lift") || strstr(lower_hero, "elevator"))
				interaction_type = INTERACTION_ELEVATOR;
			else if (strstr(lower_hero, "door") || strstr(lower_hero, "gate"))
				interaction_type = INTERACTION_DOOR;
			else if (strstr(lower_hero, "pistol") || strstr(lower_hero, "weapon")
				|| strstr(lower_hero, "gun") || strstr(lower_hero, "beretta"))
				interaction_type = INTERACTION_WEAPON;
			else if (strstr(lower_hero, "key") || strstr(lower_hero, "ammo")
				|| strstr(lower_hero, "medikit") || strstr(lower_hero, "briefcase"))
				interaction_type = INTERACTION_PICKUP;
			if (strstr(lower_hero, "key"))
				interaction_variant = 1;
			else if (strstr(lower_hero, "medikit"))
				interaction_variant = 2;

			if (!s_frontend_scene && strstr(lower_hero, "exitbox"))
			{
				uint32_t exit_index;
				for (exit_index = 0; exit_index < 6; ++exit_index)
					s_exit_trigger_bounds[exit_index] =
						read_f32(record + 96 + exit_index * 4);
				s_exit_trigger_valid = 1;
			}
		}
		else
		{
			/* Pas de nom : verifier le type brut */
			if (read_u32(record + 4) == 28)
				continue;
		}

		if (model_id == NO_MODEL || model_id >= MAX_MODELS)
			continue;
		if ((scene_flags & 1)
			&& !(s_frontend_scene && s_frontend_state_id == UINT32_MAX))
			continue;

		for (k = 0; k < 16; ++k)
			matrix[k] = read_f32(record + 32 + k * 4);

		if (is_hero_candidate || (s_player.scene_obj_index < 0 && model_id == 1514))
		{
			s_player.scene_obj_index = (int)s_scene_object_count;
			detected_player_model = model_id;
		}

		obj = &s_scene_objects[s_scene_object_count++];
		obj->id = read_u32(record);
		obj->type = read_u32(record + 4);
		obj->model_id = model_id;
		obj->collision_disabled = is_non_solid_background(obj_name);
		obj->is_ladder = (obj_name[0] != '\0' && (strstr(obj_name, "adder") || strstr(obj_name, "ADDER"))) ? 1 : 0;
		obj->is_hidden = 0;
		obj->is_character = (uint8_t)is_character;
		obj->is_guard = (uint8_t)is_guard;
		obj->is_target = (uint8_t)is_target;
		obj->is_alive = 1;
		obj->is_alerted = 0;
		obj->interaction_type = (uint8_t)interaction_type;
		obj->interaction_open = 0;
		if (interaction_type == INTERACTION_DOOR)
		{
			obj->interaction_open = s_door_states[index];
			obj->is_hidden = obj->interaction_open;
			obj->collision_disabled = obj->interaction_open;
		}
		obj->interaction_variant = (uint8_t)interaction_variant;
		obj->interaction_target_y = 0.0f;
		obj->position[0] = matrix[12];
		obj->position[1] = matrix[13];
		obj->position[2] = matrix[14];
		obj->patrol_origin[0] = obj->position[0];
		obj->patrol_origin[1] = obj->position[1];
		obj->patrol_origin[2] = obj->position[2];
		obj->patrol_phase = (float)(obj->id % 628) * 0.01f;
		obj->alert_timer = 0.0f;
		obj->search_angle = obj->patrol_phase;

		/*
		 * Matrice Hitman : row-major, convention point x matrice.
		 * On transpose pour la convention colonne-vecteur du PICA200.
		 * C3D_FVec stocke en WZYX.
		 */
		{
			C3D_Mtx *wm = &obj->world_matrix;
			uint32_t row_i, col_i;
			for (row_i = 0; row_i < 4; ++row_i)
			{
				float vals[4];
				for (col_i = 0; col_i < 4; ++col_i)
					vals[col_i] = matrix[col_i * 4 + row_i];
				wm->m[row_i * 4 + 3] = vals[0]; /* x */
				wm->m[row_i * 4 + 2] = vals[1]; /* y */
				wm->m[row_i * 4 + 1] = vals[2]; /* z */
				wm->m[row_i * 4 + 0] = vals[3]; /* w */
			}
		}

		for (k = 0; k < 6; ++k)
			obj->bounds[k] = read_f32(record + 96 + k * 4);

		obj->center[0] = (obj->bounds[0] + obj->bounds[3]) * 0.5f;
		obj->center[1] = (obj->bounds[1] + obj->bounds[4]) * 0.5f;
		obj->center[2] = (obj->bounds[2] + obj->bounds[5]) * 0.5f;

		{
			float hx = (obj->bounds[3] - obj->bounds[0]) * 0.5f;
			float hy = (obj->bounds[4] - obj->bounds[1]) * 0.5f;
			float hz = (obj->bounds[5] - obj->bounds[2]) * 0.5f;
			obj->radius = sqrtf(hx * hx + hy * hy + hz * hz);
			if (obj->radius < 100.0f)
				obj->radius = 100.0f;

			if (is_target)
				s_target_scene_object = (int)(s_scene_object_count - 1);
		}
	}

	free(data);

	/*
	 * Position de depart :
	 * - C1_1 : position connue
	 * - autre mission avec 47 dans la scene : sa position
	 * - sinon : centre de la carte, en camera libre
	 */
	s_spawn_fallback = 0;
	s_player.position[0] = 0.0f;
	s_player.position[1] = 0.0f;
	s_player.position[2] = 0.0f;
	s_player.animation_state = ANIMATION_IDLE;
	s_player.animation_time = 0.0f;
	s_player.attack_timer = 0.0f;
	if (strcmp(s_mission_name, DEFAULT_MISSION) == 0)
	{
		s_player.position[0] = 1217.88f;
		s_player.position[1] = 0.08f;
		s_player.position[2] = -4939.37f;
	}
	else if (s_player.scene_obj_index >= 0)
	{
		const SceneObject *spawn = &s_scene_objects[s_player.scene_obj_index];
		s_player.position[0] = spawn->position[0];
		s_player.position[1] = spawn->position[1];
		s_player.position[2] = spawn->position[2];
	}
	else
	{
		float sx = 0.0f, sy = 0.0f, sz = 0.0f;
		uint32_t n = 0;
		uint32_t si;
		for (si = 0; si < s_scene_object_count; ++si)
		{
			const SceneObject *so = &s_scene_objects[si];
			if (so->model_id == detected_player_model && detected_player_model != NO_MODEL)
				continue;
			sx += so->center[0];
			sy += so->center[1];
			sz += so->center[2];
			++n;
		}
		if (n > 0)
		{
			s_player.position[0] = sx / (float)n;
			s_player.position[1] = sy / (float)n + 1000.0f;
			s_player.position[2] = sz / (float)n;
		}
		s_spawn_fallback = 1;
	}
	s_player.yaw = 0.0f;
	s_player.vy = 0.0f;
	if (detected_player_model != NO_MODEL)
		s_player.model_id = detected_player_model;
	else if (s_player.scene_obj_index >= 0)
		s_player.model_id = s_scene_objects[s_player.scene_obj_index].model_id;
	else
		s_player.model_id = 1514;
	s_player.animation_state = ANIMATION_IDLE;
	s_player.animation_time = 0.0f;
	s_player.attack_timer = 0.0f;

	if (s_frontend_scene)
	{
		s_player.scene_obj_index = -1;
		s_player.model_id = NO_MODEL;
		s_player.vy = 0.0f;
		s_spawn_fallback = 1;
		s_camera_mode = CAMERA_MODE_FREE;
		if (s_frontend_state_id == UINT32_MAX)
			frame_cutscene_preview();
		else if (!has_interface_camera)
		{
			s_camera.position[0] = 0.0f;
			s_camera.position[1] = 0.0f;
			s_camera.position[2] = 0.0f;
			s_camera.yaw = 3.14159265f;
			s_camera.pitch = 0.0f;
		}
		return 1;
	}

	if (s_player.scene_obj_index < 0 && s_scene_object_count < MAX_SCENE_OBJECTS)
	{
		SceneObject *p_obj;
		s_player.scene_obj_index = (int)s_scene_object_count++;
		p_obj = &s_scene_objects[s_player.scene_obj_index];
		memset(p_obj, 0, sizeof(*p_obj));
		p_obj->id = 0x4747;
		p_obj->model_id = s_player.model_id;
	}

	/* Poser 47 sur le sol (si on en trouve un) */
	if (!s_spawn_fallback)
	{
		float g;
		float start_y = s_player.position[1] + 200.0f;
		if (ground_height(s_player.position[0], start_y,
			s_player.position[2], &g) && g < start_y)
			s_player.position[1] = g + PLAYER_GROUND_CLEARANCE;
	}
	s_camera_mode = s_spawn_fallback ? CAMERA_MODE_FREE : CAMERA_MODE_THIRD_PERSON;

	if (s_player.scene_obj_index >= 0)
	{
		player_update_matrix(&s_scene_objects[s_player.scene_obj_index],
			s_player.position[0], s_player.position[1], s_player.position[2], s_player.yaw);
	}

	/* Position camera 3eme personne derriere 47 */
	s_cam_orbit_yaw = s_player.yaw;
	s_cam_orbit_pitch = 0.20f;
	s_cam_orbit_dist = 360.0f;
	s_cam_target_y = s_player.position[1];

	s_camera.position[0] = s_player.position[0] - sinf(s_cam_orbit_yaw) * cosf(s_cam_orbit_pitch) * s_cam_orbit_dist;
	s_camera.position[1] = s_player.position[1] + 130.0f + sinf(s_cam_orbit_pitch) * s_cam_orbit_dist;
	s_camera.position[2] = s_player.position[2] - cosf(s_cam_orbit_yaw) * cosf(s_cam_orbit_pitch) * s_cam_orbit_dist;
	s_camera.yaw = s_cam_orbit_yaw;
	s_camera.pitch = -s_cam_orbit_pitch;

	/* 47 d'abord */
	if (s_player.model_id != NO_MODEL)
		model_try_load(s_player.model_id);

	/* Modele permanent Agent 47 (tete + costume) */
	if (!s_frontend_scene)
		load_hitman_model();

	return s_scene_object_count > 0;
}

/* Decharge toute la mission courante (modeles, textures, objets) */
static void scene_unload(void)
{
	uint32_t i;

	stop_mission_audio();

	/* Liberation du modele permanent Agent 47 avant de vider le cache textures */
	if (s_hitman_model_loaded)
	{
		model_release(&s_hitman_model);
		memset(&s_hitman_model, 0, sizeof(s_hitman_model));
		s_hitman_model_loaded = 0;
		s_hitman_head_slot = -1;
		s_hitman_suit_slot = -1;
	}

	for (i = 0; i < MAX_MODELS; ++i)
	{
		if (s_models[i].loaded)
			model_release(&s_models[i]);
	}
	for (i = 0; i < s_texture_cache_count; ++i)
	{
		if (s_texture_cache[i].state == 1)
			C3D_TexDelete(&s_texture_cache[i].texture);
		s_texture_cache[i].state = 0;
	}
	s_texture_cache_count = 0;
	if (s_tex_index_data)
	{
		free(s_tex_index_data);
		s_tex_index_data = NULL;
		s_tex_index_size = 0;
	}
	if (s_script_data)
	{
		free(s_script_data);
		s_script_data = NULL;
		s_script_size = 0;
	}
	/* Remet a zero les drapeaux (echecs, reessais) pour la prochaine mission */
	memset(s_models, 0, sizeof(s_models));
	s_tex_loaded = 0;
	s_tex_failed = 0;
	s_models_loaded = 0;
	s_models_failed = 0;
	s_scene_object_count = 0;
	s_player.scene_obj_index = -1;
	s_target_scene_object = -1;
	s_exit_trigger_valid = 0;
	s_mission_target_alive = 1;
	s_mission_complete = 0;
	s_mission_failed = 0;
	s_player_health = 100.0f;
	s_mission_message[0] = '\0';
}

static void scene_free_all(void)
{
	scene_unload();
	/* Liberation du modele permanent Agent 47 */
	if (s_hitman_model_loaded)
	{
		model_release(&s_hitman_model);
		memset(&s_hitman_model, 0, sizeof(s_hitman_model));
		s_hitman_model_loaded = 0;
		s_hitman_head_slot = -1;
		s_hitman_suit_slot = -1;
	}
	if (s_white_texture_initialized)
	{
		C3D_TexDelete(&s_white_texture);
		s_white_texture_initialized = 0;
	}
	if (s_modulation_white_texture_initialized)
	{
		C3D_TexDelete(&s_modulation_white_texture);
		s_modulation_white_texture_initialized = 0;
	}
}

/* Le brouillard suit la distance d'affichage choisie */
static void fog_rebuild(void)
{
	/* Plan lointain colle a la distance d'affichage : meilleure precision de profondeur */
	float far_plane = s_view_dist + 4000.0f;
	Mtx_PerspTilt(&s_projection, C3D_AngleFromDegrees(60.0f),
		C3D_AspectRatioTop, NEAR_PLANE, far_plane, false);
	FogLut_Exp(&s_fog_lut, 1.15f / s_view_dist, 1.6f, NEAR_PLANE, far_plane);
	if (s_fog_enabled)
		C3D_FogLutBind(&s_fog_lut);
}

static void fog_apply(void)
{
	if (s_fog_enabled)
	{
		C3D_FogGasMode(GPU_FOG, GPU_PLAIN_DENSITY, false);
		C3D_FogColor(0x181820);
		C3D_FogLutBind(&s_fog_lut);
	}
	else
	{
		C3D_FogGasMode(GPU_NO_FOG, GPU_PLAIN_DENSITY, false);
	}
}

static int scene_init(void)
{
	s_shader_binary = DVLB_ParseFile((u32 *)vshader_shbin, vshader_shbin_size);
	if (!s_shader_binary)
		return 0;
	if (R_FAILED(shaderProgramInit(&s_shader_program)))
		return 0;
	shaderProgramSetVsh(&s_shader_program, &s_shader_binary->DVLE[0]);
	C3D_BindProgram(&s_shader_program);

	s_projection_location = shaderInstanceGetUniformLocation(
		s_shader_program.vertexShader, "projection");
	s_model_view_location = shaderInstanceGetUniformLocation(
		s_shader_program.vertexShader, "modelView");

	AttrInfo_Init(C3D_GetAttrInfo());
	AttrInfo_AddLoader(C3D_GetAttrInfo(), 0, GPU_FLOAT, 3);
	AttrInfo_AddLoader(C3D_GetAttrInfo(), 1, GPU_FLOAT, 2);
	AttrInfo_AddLoader(C3D_GetAttrInfo(), 2, GPU_FLOAT, 4);
	AttrInfo_AddLoader(C3D_GetAttrInfo(), 3, GPU_FLOAT, 2);

	Mtx_PerspTilt(&s_projection, C3D_AngleFromDegrees(60.0f),
		C3D_AspectRatioTop, NEAR_PLANE, FAR_PLANE, false);

	/*
	 * Brouillard : les unites sont des centimetres. L'ancienne densite (0.04)
	 * rendait TOUT opaque au-dela de ~60 unites, donc la scene entiere etait
	 * noyee dans la couleur du brouillard. Ici : visible vers 60 m, dense vers 160 m.
	 */
	fog_rebuild();
	fog_apply();

	/* Texture blanche pour surfaces sans texture */
	if (!s_white_texture_initialized)
	{
		if (C3D_TexInit(&s_white_texture, 8, 8, GPU_RGBA8))
		{
			/* Teinte neutre gris/ombre au lieu d'un blanc aveuglant 0xFF */
			memset(s_white_texture.data, 0x70, 8 * 8 * 4);
			C3D_TexFlush(&s_white_texture); /* indispensable : sinon le GPU lit du vide */
			C3D_TexSetFilter(&s_white_texture, GPU_LINEAR, GPU_LINEAR);
			C3D_TexSetWrap(&s_white_texture, GPU_REPEAT, GPU_REPEAT);
			s_white_texture_initialized = 1;
		}
	}
	if (!s_modulation_white_texture_initialized)
	{
		if (C3D_TexInit(&s_modulation_white_texture, 8, 8, GPU_RGBA8))
		{
			memset(s_modulation_white_texture.data, 0xFF, 8 * 8 * 4);
			C3D_TexFlush(&s_modulation_white_texture);
			C3D_TexSetFilter(
				&s_modulation_white_texture, GPU_LINEAR, GPU_LINEAR);
			C3D_TexSetWrap(
				&s_modulation_white_texture, GPU_REPEAT, GPU_REPEAT);
			s_modulation_white_texture_initialized = 1;
		}
	}

	C3D_TexEnv *environment = C3D_GetTexEnv(0);
	C3D_TexEnvInit(environment);
	C3D_TexEnvSrc(environment, C3D_Both,
		GPU_TEXTURE0, GPU_PRIMARY_COLOR, 0);
	C3D_TexEnvFunc(environment, C3D_Both, GPU_MODULATE);

	environment = C3D_GetTexEnv(1);
	C3D_TexEnvInit(environment);
	C3D_TexEnvSrc(environment, C3D_Both,
		GPU_TEXTURE1, GPU_PREVIOUS, 0);
	C3D_TexEnvFunc(environment, C3D_Both, GPU_MODULATE);

	C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
		GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
	C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
	C3D_CullFace(GPU_CULL_NONE);
	C3D_AlphaTest(false, GPU_GEQUAL, 26);

	return 1;
}

static int compare_visible_objects(const void *a, const void *b)
{
	const VisibleObject *oa = (const VisibleObject *)a;
	const VisibleObject *ob = (const VisibleObject *)b;
	if (oa->dist_sq < ob->dist_sq) return -1;
	if (oa->dist_sq > ob->dist_sq) return 1;
	return 0;
}

static void scene_draw(void)
{
	uint32_t index;
	uint32_t v;
	uint32_t visible_count = 0;
	C3D_Mtx view_matrix;
	const Model *last_model = NULL;

	/* Demi-angles du champ de vision (fov vertical 60 deg, ecran 400x240) */
	const float tan_v = 0.57735f * 1.08f;
	const float tan_h = 0.57735f * C3D_AspectRatioTop * 1.08f;
	const float norm_v = sqrtf(1.0f + tan_v * tan_v);
	const float norm_h = sqrtf(1.0f + tan_h * tan_h);

	/* Repere camera dans le monde */
	float cos_pitch = cosf(s_camera.pitch);
	float forward_x = sinf(s_camera.yaw) * cos_pitch;
	float forward_y = sinf(s_camera.pitch);
	float forward_z = cosf(s_camera.yaw) * cos_pitch;
	float right_x = cosf(s_camera.yaw);
	float right_z = -sinf(s_camera.yaw);
	/* up = right x forward (right_y = 0) */
	float up_x = -right_z * forward_y;
	float up_y = right_z * forward_x - right_x * forward_z;
	float up_z = right_x * forward_y;

	C3D_FVec cam_pos = FVec3_New(s_camera.position[0], s_camera.position[1], s_camera.position[2]);
	C3D_FVec cam_target = FVec3_New(
		s_camera.position[0] + forward_x,
		s_camera.position[1] + forward_y,
		s_camera.position[2] + forward_z);
	C3D_FVec cam_up = FVec3_New(0.0f, 1.0f, 0.0f);

	s_drawn_objects = 0;
	s_drawn_triangles = 0;
	s_draw_calls = 0;

	Mtx_LookAt(&view_matrix, cam_pos, cam_target, cam_up, false);
	C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_projection_location, &s_projection);

	/* Selection des objets visibles : distance + frustum (sphere englobante) */
	for (index = 0; index < s_scene_object_count; ++index)
	{
		const SceneObject *obj = &s_scene_objects[index];
		float dx, dy, dz, dist_sq, xc, yc, zc, r, max_dist;
		Model *model;

		if (s_hitman_model_loaded && index == (uint32_t)s_player.scene_obj_index)
			continue;
		if (!obj->is_alive || obj->is_hidden)
			continue;

		if (obj->model_id >= MAX_MODELS)
			continue;

		model = &s_models[obj->model_id];
		if (!model->loaded || !model->vertices || model->batch_count == 0)
			continue;

		dx = obj->center[0] - s_camera.position[0];
		dy = obj->center[1] - s_camera.position[1];
		dz = obj->center[2] - s_camera.position[2];
		dist_sq = dx * dx + dy * dy + dz * dz;
		r = obj->radius + 50.0f;

		max_dist = s_view_dist + r;
		if (dist_sq > max_dist * max_dist)
			continue;

		zc = dx * forward_x + dy * forward_y + dz * forward_z;
		if (zc < -r)
			continue;

		/* Cotes gauche / droite */
		xc = dx * right_x + dz * right_z;
		if (fabsf(xc) - zc * tan_h > r * norm_h)
			continue;

		/* Haut / bas */
		yc = dx * up_x + dy * up_y + dz * up_z;
		if (fabsf(yc) - zc * tan_v > r * norm_v)
			continue;

		s_visible_objects[visible_count].obj_index = index;
		s_visible_objects[visible_count].dist_sq = dist_sq;
		visible_count++;
	}

	/* Tri front-to-back */
	if (visible_count > 1)
		qsort(s_visible_objects, visible_count, sizeof(VisibleObject), compare_visible_objects);

	for (v = 0; v < visible_count; ++v)
	{
		const SceneObject *obj;
		Model *model;
		C3D_Mtx model_view;
		uint32_t b;

		index = s_visible_objects[v].obj_index;
		obj = &s_scene_objects[index];
		model = &s_models[obj->model_id];

		Mtx_Multiply(&model_view, &view_matrix, &obj->world_matrix);
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_model_view_location, &model_view);

		if (last_model != model)
		{
			BufInfo_Init(C3D_GetBufInfo());
			BufInfo_Add(C3D_GetBufInfo(), model->vertices, sizeof(Vertex), 4, 0x3210);
			last_model = model;
		}

		for (b = 0; b < model->batch_count; ++b)
		{
			const DrawBatch *batch = &model->batches[b];

			if (s_draw_calls >= MAX_FRAME_DRAW_CALLS)
				break;

			/* Faces sans texture ni lightmap = volumes d'aide invisibles : on ne les dessine pas */
			if (batch->texture_id == NO_TEXTURE && batch->light_texture_id == NO_TEXTURE)
				continue;

			if (batch->texture_slot >= 0
				&& (uint32_t)batch->texture_slot < s_texture_cache_count
				&& s_texture_cache[batch->texture_slot].state == 1)
			{
				uint32_t point_flag = batch->texture_kind == 2
					? FTX_FLAG_LIGHTMAP_POINT : FTX_FLAG_TEXTURE_POINT;
				GPU_TEXTURE_FILTER_PARAM filter =
					(batch->face_flags & point_flag)
					? GPU_NEAREST : GPU_LINEAR;
				C3D_TexSetFilter(
					&s_texture_cache[batch->texture_slot].texture,
					filter, filter);
				C3D_TexSetFilterMipmap(
					&s_texture_cache[batch->texture_slot].texture,
					filter);
				C3D_TexBind(0, &s_texture_cache[batch->texture_slot].texture);
			}
			else if (s_white_texture_initialized)
			{
				C3D_TexBind(0, &s_white_texture);
			}

			if (batch->light_texture_slot >= 0
				&& (uint32_t)batch->light_texture_slot < s_texture_cache_count
				&& s_texture_cache[batch->light_texture_slot].state == 1)
			{
				GPU_TEXTURE_FILTER_PARAM filter =
					(batch->face_flags & FTX_FLAG_LIGHTMAP_POINT)
					? GPU_NEAREST : GPU_LINEAR;
				C3D_TexSetFilter(
					&s_texture_cache[batch->light_texture_slot].texture,
					filter, filter);
				C3D_TexSetFilterMipmap(
					&s_texture_cache[batch->light_texture_slot].texture,
					filter);
				C3D_TexBind(1,
					&s_texture_cache[batch->light_texture_slot].texture);
			}
			else if (s_modulation_white_texture_initialized)
			{
				C3D_TexBind(1, &s_modulation_white_texture);
			}

			C3D_AlphaTest(
				(batch->face_flags & FTX_FLAG_OPACITY_TEST) != 0,
				GPU_GEQUAL, 26);
			if (batch->face_flags & FTX_FLAG_OPACITY_TEST)
			{
				C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
					GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
					GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
				C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
			}
			else
			{
				C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
					GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
				C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
			}
			C3D_DrawElements(GPU_TRIANGLES, batch->index_count,
				C3D_UNSIGNED_SHORT,
				(uint16_t *)model->indices + batch->first_index);

			s_drawn_triangles += batch->index_count / 3;
			s_draw_calls++;
		}
		s_drawn_objects++;
		if (s_draw_calls >= MAX_FRAME_DRAW_CALLS)
			break;
	}

	/* === Dessin du modele permanent Agent 47 (3eme personne ou camera libre) === */
	if (!s_frontend_scene
		&& s_hitman_model_loaded && s_hitman_model.vertices
		&& s_player.scene_obj_index >= 0
		&& (uint32_t)s_player.scene_obj_index < s_scene_object_count)
	{
		const SceneObject *pobj = &s_scene_objects[s_player.scene_obj_index];
		C3D_Mtx model_view;
		uint32_t hb;
		Mtx_Multiply(&model_view, &view_matrix, &pobj->world_matrix);
		C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_model_view_location, &model_view);
		BufInfo_Init(C3D_GetBufInfo());
		BufInfo_Add(C3D_GetBufInfo(), s_hitman_model.vertices, sizeof(Vertex), 4, 0x3210);
		for (hb = 0; hb < s_hitman_model.batch_count; ++hb)
		{
			const DrawBatch *batch = &s_hitman_model.batches[hb];
			if (s_draw_calls >= MAX_FRAME_DRAW_CALLS) break;
			if (batch->texture_slot >= 0
				&& (uint32_t)batch->texture_slot < s_texture_cache_count
				&& s_texture_cache[batch->texture_slot].state == 1)
				C3D_TexBind(0, &s_texture_cache[batch->texture_slot].texture);
			else if (s_white_texture_initialized)
				C3D_TexBind(0, &s_white_texture);
			if (s_modulation_white_texture_initialized)
				C3D_TexBind(1, &s_modulation_white_texture);
			C3D_AlphaTest((batch->face_flags & FTX_FLAG_OPACITY_TEST) != 0, GPU_GEQUAL, 26);
			if (batch->face_flags & FTX_FLAG_OPACITY_TEST)
			{
				C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
					GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA,
					GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
				C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_COLOR);
			}
			else
			{
				C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
					GPU_ONE, GPU_ZERO, GPU_ONE, GPU_ZERO);
				C3D_DepthTest(true, GPU_GREATER, GPU_WRITE_ALL);
			}
			C3D_DrawElements(GPU_TRIANGLES, batch->index_count,
				C3D_UNSIGNED_SHORT,
				(uint16_t *)s_hitman_model.indices + batch->first_index);
			s_drawn_triangles += batch->index_count / 3;
			s_draw_calls++;
		}
		s_drawn_objects++;
	}
}

static void scene_exit(void)
{
	scene_free_all();
	if (s_shader_program.vertexShader)
		shaderProgramFree(&s_shader_program);
	if (s_shader_binary)
		DVLB_Free(s_shader_binary);
	if (s_top_target)
		C3D_RenderTargetDelete(s_top_target);
}

static void log_init(void)
{
	mkdir("sdmc:/3ds", 0777);
	mkdir("sdmc:/3ds/hitman47", 0777);
	s_log = fopen("sdmc:/3ds/hitman47/log.txt", "a");
	log_message("Hitman 47 New 3DS application started");
}

static void render_blank_frame(void)
{
	if (s_citro3d_initialized && s_top_target
		&& C3D_FrameBegin(C3D_FRAME_SYNCDRAW))
	{
		C3D_RenderTargetClear(s_top_target, C3D_CLEAR_ALL, CLEAR_COLOR, 0);
		C3D_FrameDrawOn(s_top_target);
		C3D_FrameEnd(0);
	}
}

/* Dessine une barre de chargement sur l'ecran du bas (console).
 * fraction = 0.0 a 1.0, label = texte a afficher sous la barre. */
static void render_loading_bar(float fraction, const char *label)
{
	/* Largeur en caracteres (l'ecran du bas fait 40 colonnes en console 3DS) */
	const int BAR_WIDTH = 36;
	char bar[40];
	int filled, i;

	if (fraction < 0.0f) fraction = 0.0f;
	if (fraction > 1.0f) fraction = 1.0f;
	filled = (int)(fraction * BAR_WIDTH);

	bar[0] = '[';
	for (i = 1; i <= BAR_WIDTH; ++i)
		bar[i] = (i <= filled) ? '#' : '-';
	bar[BAR_WIDTH + 1] = ']';
	bar[BAR_WIDTH + 2] = '\0';

	/* Deplace le curseur en haut, efface l'ecran, puis affiche */
	printf("\x1b[1;1H");
	printf("=== Hitman 47 - Chargement ===\x1b[K\n\n");
	printf("  Mission : %s\x1b[K\n\n", s_mission_name);
	printf("  %s  %3d%%\x1b[K\n\n", bar, (int)(fraction * 100.0f));
	printf("  %-.36s\x1b[K\n", label ? label : "");
}

/* Compte combien de modeles de la scene ne sont ni charges ni en echec. */
static int count_models_to_load(void)
{
	int count = 0;
	uint32_t i;
	for (i = 0; i < s_scene_object_count; ++i)
	{
		uint32_t mid = s_scene_objects[i].model_id;
		if (mid < MAX_MODELS && !s_models[mid].loaded && !s_models[mid].failed)
			count++;
	}
	return count;
}

/* Charge une mission, un menu ou une scene de cinematique. */
static int start_named_scene(const char *scene_name, uint32_t frontend_state)
{
	char line[96];
	int total_models;
	int pass;

	snprintf(s_mission_name, sizeof(s_mission_name), "%s", scene_name);
	s_frontend_scene = !is_primary_mission_name(scene_name);
	s_frontend_state_id = frontend_state;
	s_error[0] = '\0';
	s_fail_logged = 0;

	snprintf(line, sizeof(line), "Chargement de %s", s_mission_name);
	log_message(line);

	/* --- Phase 1 : lecture de la scene (rapide) --- */
	printf("\x1b[2J");
	render_loading_bar(0.0f, "Lecture de la scene...");
	render_blank_frame();

	if (!scene_load())
	{
		if (!s_error[0])
			snprintf(s_error, sizeof(s_error), "Impossible de charger %s", s_mission_name);
		scene_unload();
		return 0;
	}

	/* --- Phase 2 : pre-chargement de tous les modeles proches --- */
	total_models = (int)s_scene_object_count;
	if (total_models < 1)
		total_models = 1;

	for (pass = 0; pass < 512; ++pass)
	{
		int remaining;
		int loaded_now;
		float progress;
		char status[64];

		/* Charge un lot de modeles */
		stream_models(8, s_view_dist * 2.0f);

		remaining = count_models_to_load();
		loaded_now = (int)s_models_loaded;
		progress = 0.05f + 0.95f * (float)loaded_now / (float)(loaded_now + remaining + 1);

		snprintf(status, sizeof(status), "%d modeles charges, %d restants",
			loaded_now, remaining);
		render_loading_bar(progress, status);

		/* On affiche la barre sur l'ecran du bas en rendant une frame vide sur le haut */
		if (s_citro3d_initialized && s_top_target && C3D_FrameBegin(C3D_FRAME_SYNCDRAW))
		{
			C3D_RenderTargetClear(s_top_target, C3D_CLEAR_ALL, CLEAR_COLOR, 0);
			C3D_FrameDrawOn(s_top_target);
			C3D_FrameEnd(0);
		}

		/* Arret quand plus rien a charger ou si la memoire est trop pleine */
		if (remaining == 0)
			break;
		if (linearSpaceFree() < LOW_LINEAR_NOSTREAM)
			break;
	}

	render_loading_bar(1.0f, "Pret !");
	if (s_citro3d_initialized && s_top_target && C3D_FrameBegin(C3D_FRAME_SYNCDRAW))
	{
		C3D_RenderTargetClear(s_top_target, C3D_CLEAR_ALL, CLEAR_COLOR, 0);
		C3D_FrameDrawOn(s_top_target);
		C3D_FrameEnd(0);
	}

	return 1;
}

static int start_mission(int index)
{
	return start_named_scene(s_mission_names[index], 0);
}

static int switch_named_scene(const char *scene_name, uint32_t frontend_state)
{
	render_blank_frame();
	scene_unload();
	return start_named_scene(scene_name, frontend_state);
}

static void update_guards(float delta_seconds, u32 keys)
{
	uint32_t i;

	if (s_script_event_alarm && !s_script_alarm_triggered)
	{
		for (i = 0; i < s_scene_object_count; ++i)
		{
			if (s_scene_objects[i].is_guard
				&& s_scene_objects[i].is_alive)
				s_scene_objects[i].is_alerted = 1;
		}
		s_script_alarm_triggered = 1;
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Alarme declenchee par le script.");
	}

	for (i = 0; i < s_scene_object_count; ++i)
	{
		SceneObject *guard = &s_scene_objects[i];
		float dx = s_player.position[0] - guard->position[0];
		float dz = s_player.position[2] - guard->position[2];
		float distance = sqrtf(dx * dx + dz * dz);
		float new_y;

		if (!guard->is_guard || !guard->is_alive)
			continue;

		if (distance < 900.0f
			|| (keys & KEY_B && distance < 600.0f))
		{
			guard->is_alerted = 1;
			guard->alert_timer = 8.0f;
			snprintf(s_mission_message, sizeof(s_mission_message),
				distance < 900.0f ? "Un garde a vous en vue."
					: "Un garde a entendu votre course.");
		}

		if (!guard->is_alerted)
		{
			float patrol_x = guard->patrol_origin[0]
				+ sinf(s_player.animation_time * 0.35f + guard->patrol_phase) * 180.0f;
			float patrol_z = guard->patrol_origin[2]
				+ cosf(s_player.animation_time * 0.35f + guard->patrol_phase) * 180.0f;
			float patrol_dx = patrol_x - guard->position[0];
			float patrol_dz = patrol_z - guard->position[2];
			float patrol_len = sqrtf(patrol_dx * patrol_dx + patrol_dz * patrol_dz);

			if (patrol_len > 1.0f)
			{
				float speed = 55.0f * delta_seconds;
				float target_x = guard->position[0] + patrol_dx / patrol_len * speed;
				float target_z = guard->position[2] + patrol_dz / patrol_len * speed;
				if (can_move_to(guard->position[0], guard->position[1],
					guard->position[2], target_x, target_z, &new_y))
				{
					guard->position[0] = target_x;
					guard->position[2] = target_z;
					player_update_matrix(guard, guard->position[0],
						guard->position[1], guard->position[2],
						atan2f(patrol_dx, patrol_dz));
				}
			}
			continue;
		}

		if (guard->alert_timer > 0.0f)
			guard->alert_timer -= delta_seconds;

		if (distance > 170.0f && distance > 0.01f)
		{
			float speed = 90.0f * delta_seconds;
			float target_x = guard->position[0] + dx / distance * speed;
			float target_z = guard->position[2] + dz / distance * speed;
			if (can_move_to(guard->position[0], guard->position[1],
				guard->position[2], target_x, target_z, &new_y))
			{
				guard->position[0] = target_x;
				guard->position[2] = target_z;
				if (new_y >= guard->position[1] - STEP_UP
					&& new_y <= guard->position[1] + STEP_UP)
					guard->position[1] = new_y + PLAYER_GROUND_CLEARANCE;
				player_update_matrix(guard, guard->position[0],
					guard->position[1], guard->position[2],
					atan2f(dx, dz));
			}
		}
		else if (distance <= 170.0f)
		{
			s_player_health -= 12.0f * delta_seconds;
			if (s_player_health < 0.0f)
				s_player_health = 0.0f;
			if (s_player_health == 0.0f)
			{
				s_mission_failed = 1;
				snprintf(s_mission_message, sizeof(s_mission_message),
					"Mission echouee : 47 est neutralise.");
			}
		}

		if (guard->alert_timer <= 0.0f)
		{
			guard->is_alerted = 0;
			guard->search_angle += delta_seconds * 0.7f;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Le garde reprend sa patrouille.");
		}
	}
}

static int player_attack(void)
{
	uint32_t i;
	int nearest = -1;
	float nearest_distance_sq = 420.0f * 420.0f;

	s_player.animation_state = ANIMATION_ATTACK;
	s_player.attack_timer = 0.45f;

	for (i = 0; i < s_scene_object_count; ++i)
	{
		const SceneObject *npc = &s_scene_objects[i];
		float dx, dz, distance_sq;

		if ((!npc->is_target && !npc->is_guard) || !npc->is_alive)
			continue;

		dx = npc->position[0] - s_player.position[0];
		dz = npc->position[2] - s_player.position[2];
		distance_sq = dx * dx + dz * dz;
		if (distance_sq < nearest_distance_sq)
		{
			nearest_distance_sq = distance_sq;
			nearest = (int)i;
		}
	}

	if (nearest < 0)
	{
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Aucune cible a portee.");
		return 0;
	}

	{
		SceneObject *npc = &s_scene_objects[nearest];
		npc->is_alive = 0;
		npc->is_hidden = 1;
		if (npc->is_target)
		{
			s_mission_target_alive = 0;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Objectif termine : cible eliminee.");
		}
		else
		{
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Garde neutralise.");
		}
	}
	return 1;
}

static int player_interact(void)
{
	uint32_t i;
	int nearest = -1;
	float nearest_distance_sq = 420.0f * 420.0f;

	for (i = 0; i < s_scene_object_count; ++i)
	{
		SceneObject *obj = &s_scene_objects[i];
		float dx, dz, distance_sq;

		if (!obj->interaction_type)
			continue;

		dx = obj->position[0] - s_player.position[0];
		dz = obj->position[2] - s_player.position[2];
		distance_sq = dx * dx + dz * dz;
		if (distance_sq < nearest_distance_sq)
		{
			nearest_distance_sq = distance_sq;
			nearest = (int)i;
		}
	}

	if (nearest < 0)
		return 0;

	{
		SceneObject *obj = &s_scene_objects[nearest];
		if (obj->interaction_type == INTERACTION_DOOR)
		{
			obj->interaction_open = (uint8_t)!obj->interaction_open;
			obj->is_hidden = obj->interaction_open;
			obj->collision_disabled = obj->interaction_open;
			s_door_states[nearest] = obj->interaction_open;
			snprintf(s_mission_message, sizeof(s_mission_message),
				obj->interaction_open ? "Porte ouverte." : "Porte fermee.");
		}
		else if (obj->interaction_type == INTERACTION_ELEVATOR)
		{
			float direction = s_player.position[1] < obj->position[1] + 700.0f
				? 1400.0f : -1400.0f;
			obj->interaction_open = 1;
			obj->interaction_target_y = s_player.position[1] + direction;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Ascenseur appele.");
		}
		else if (obj->interaction_type == INTERACTION_WEAPON)
		{
			obj->is_hidden = 1;
			obj->collision_disabled = 1;
			s_weapon_equipped = 1;
			s_weapon_ammo += 12;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Arme ramassee : 12 munitions.");
		}
		else
		{
			obj->is_hidden = 1;
			obj->collision_disabled = 1;
			if (obj->interaction_variant == 1)
				s_inventory_keys++;
			else if (obj->interaction_variant == 2)
				s_inventory_medkits++;
			else
				s_weapon_ammo += 6;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Objet ramasse.");
		}
	}
	return 1;
}

static void player_fire(void)
{
	uint32_t i;
	int nearest = -1;
	float nearest_distance_sq = 1400.0f * 1400.0f;

	if (!s_weapon_equipped || s_weapon_ammo <= 0)
	{
		snprintf(s_mission_message, sizeof(s_mission_message),
			s_weapon_equipped ? "Plus de munitions." : "Aucune arme equipee.");
		return;
	}

	for (i = 0; i < s_scene_object_count; ++i)
	{
		SceneObject *npc = &s_scene_objects[i];
		float dx, dz, distance_sq;

		if (!npc->is_guard || !npc->is_alive)
			continue;
		dx = npc->position[0] - s_player.position[0];
		dz = npc->position[2] - s_player.position[2];
		distance_sq = dx * dx + dz * dz;
		if (distance_sq < nearest_distance_sq)
		{
			nearest_distance_sq = distance_sq;
			nearest = (int)i;
		}
	}

	s_weapon_ammo--;
	s_player.attack_timer = 0.25f;
	if (nearest >= 0)
	{
		s_scene_objects[nearest].is_alive = 0;
		s_scene_objects[nearest].is_hidden = 1;
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Garde neutralise a distance.");
	}
	else
	{
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Munition depensee.");
	}
}

static void update_play(u32 keys, u32 keys_down, circlePosition cpad,
	circlePosition cstick, touchPosition touch, float delta_seconds)
{
	float rot_speed = 2.0f;
	float speed = (keys & KEY_B) ? 3000.0f : 1200.0f;
	float prev_dist = s_view_dist;
	uint32_t interaction_index;

	if (keys_down & KEY_TOUCH)
	{
		if (touch.px < 160)
		{
			s_inventory_open = !s_inventory_open;
			s_map_open = 0;
		}
		else
		{
			s_map_open = !s_map_open;
			s_inventory_open = 0;
		}
	}

	s_player.animation_time += delta_seconds;
	if (s_player.attack_timer > 0.0f)
		s_player.attack_timer = fmaxf(0.0f,
			s_player.attack_timer - delta_seconds);

	if (s_script_event_dialogue && s_mission_message[0] == '\0')
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Dialogue en cours.");
	if (s_script_event_objective && s_mission_target_alive)
		snprintf(s_mission_message, sizeof(s_mission_message),
			"Objectif script : eliminer la cible.");

	for (interaction_index = 0; interaction_index < s_scene_object_count;
		++interaction_index)
	{
		SceneObject *obj = &s_scene_objects[interaction_index];
		float difference;

		if (obj->interaction_type != INTERACTION_ELEVATOR
			|| !obj->interaction_open)
			continue;

		difference = obj->interaction_target_y - s_player.position[1];
		if (fabsf(difference) < 10.0f)
		{
			s_player.position[1] = obj->interaction_target_y;
			obj->interaction_open = 0;
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Ascenseur arrive.");
		}
		else
		{
			s_player.position[1] += copysignf(
				fminf(fabsf(difference), 500.0f * delta_seconds),
				difference);
		}
	}

	if (!s_mission_complete && !s_mission_failed)
		update_guards(delta_seconds, keys);

	if (!s_mission_complete && !s_mission_failed
		&& s_mission_target_alive == 0 && s_exit_trigger_valid)
	{
		const float *b = s_exit_trigger_bounds;
		if (s_player.position[0] >= b[0] && s_player.position[0] <= b[3]
			&& s_player.position[1] >= b[1] && s_player.position[1] <= b[4]
			&& s_player.position[2] >= b[2] && s_player.position[2] <= b[5])
		{
			s_mission_complete = 1;
			if (s_mission_index < MAX_MISSIONS)
			{
				s_mission_success[s_mission_index] = 1;
				save_game_state();
			}
			snprintf(s_mission_message, sizeof(s_mission_message),
				"Mission reussie : sortie atteinte.");
		}
	}

	/* A : interagir en vue 47, attaquer si rien n'est a portee */
	if (keys_down & KEY_A)
	{
		if (s_camera_mode == CAMERA_MODE_THIRD_PERSON)
		{
			if (!player_interact())
				player_attack();
		}
		else
		{
			s_fog_enabled = !s_fog_enabled;
			fog_apply();
			save_game_state();
		}
	}

	if (keys_down & KEY_Y && s_camera_mode == CAMERA_MODE_THIRD_PERSON)
		player_fire();

	/* L / R : distance d'affichage -/+ (le brouillard suit) */
	if (keys & KEY_R)
		s_view_dist += 6000.0f * delta_seconds;
	if (keys & KEY_L)
		s_view_dist -= 6000.0f * delta_seconds;
	if (s_view_dist > MAX_VIEW_LIMIT) s_view_dist = MAX_VIEW_LIMIT;
	if (s_view_dist < MIN_VIEW_DIST) s_view_dist = MIN_VIEW_DIST;
	if (s_view_dist != prev_dist)
	{
		fog_rebuild();
		save_game_state();
	}

	/* SELECT : Agent 47 3eme personne <-> Camera Libre */
	if (keys_down & KEY_SELECT)
	{
		if (s_camera_mode == CAMERA_MODE_THIRD_PERSON)
		{
			s_camera_mode = CAMERA_MODE_FREE;
		}
		else
		{
			s_camera_mode = CAMERA_MODE_THIRD_PERSON;
			s_cam_orbit_yaw = s_player.yaw;
			s_cam_orbit_pitch = 0.20f;
		}
	}

	if (s_camera_mode == CAMERA_MODE_THIRD_PERSON)
	{
		float fwd_x, fwd_z, rgt_x, rgt_z, input_x, input_z;
		float cam_cos_p, cam_sin_p, cam_dir_x, cam_dir_y, cam_dir_z;
		float target_x, target_y, target_z, blend;

		if (abs(cstick.dx) > 15)
			s_cam_orbit_yaw -= ((float)cstick.dx / 156.0f) * rot_speed * delta_seconds;
		if (abs(cstick.dy) > 15)
			s_cam_orbit_pitch += ((float)cstick.dy / 156.0f) * rot_speed * delta_seconds;

		if (keys & KEY_DLEFT)
			s_cam_orbit_yaw -= rot_speed * delta_seconds;
		if (keys & KEY_DRIGHT)
			s_cam_orbit_yaw += rot_speed * delta_seconds;
		if (keys & KEY_DUP)
			s_cam_orbit_pitch += rot_speed * delta_seconds;
		if (keys & KEY_DDOWN)
			s_cam_orbit_pitch -= rot_speed * delta_seconds;

		if (s_cam_orbit_pitch > 0.85f) s_cam_orbit_pitch = 0.85f;
		if (s_cam_orbit_pitch < -0.30f) s_cam_orbit_pitch = -0.30f;

		fwd_x = sinf(s_cam_orbit_yaw);
		fwd_z = cosf(s_cam_orbit_yaw);
		rgt_x = cosf(s_cam_orbit_yaw);
		rgt_z = -sinf(s_cam_orbit_yaw);

		input_x = 0.0f;
		input_z = 0.0f;
		if (abs(cpad.dy) > 15)
			input_z = ((float)cpad.dy / 156.0f);
		if (abs(cpad.dx) > 15)
			input_x = ((float)cpad.dx / 156.0f);

		if (fabsf(input_x) > 0.01f || fabsf(input_z) > 0.01f)
		{
			float move_dir_x = fwd_x * input_z + rgt_x * input_x;
			float move_dir_z = fwd_z * input_z + rgt_z * input_x;
			float move_len = sqrtf(move_dir_x * move_dir_x + move_dir_z * move_dir_z);
			if (move_len > 0.01f)
			{
				float player_speed, amount, move_x, move_z;

				move_dir_x /= move_len;
				move_dir_z /= move_len;

				{
					float target_yaw = atan2f(move_dir_x, move_dir_z);
					float diff = target_yaw - s_player.yaw;
					while (diff > 3.14159265f) diff -= 6.2831853f;
					while (diff < -3.14159265f) diff += 6.2831853f;
					s_player.yaw += diff * fminf(1.0f, 14.0f * delta_seconds);
				}

				player_speed = (keys & KEY_B) ? 750.0f : 350.0f;
				amount = move_len > 1.0f ? 1.0f : move_len;
				move_x = move_dir_x * player_speed * amount * delta_seconds;
				move_z = move_dir_z * player_speed * amount * delta_seconds;

				player_move_horizontal(move_x, move_z);
			}
		}

		/* Echelle : detection et escalade */
		{
			int near_ladder = 0;
			const SceneObject *ladder_obj = NULL;
			float dummy_ground;
			ground_height_ex(s_player.position[0], s_player.position[1], s_player.position[2],
				&dummy_ground, NULL, NULL, NULL, &near_ladder, &ladder_obj);

			if (near_ladder && ladder_obj)
			{
				if (!s_player.is_climbing && (abs(cpad.dy) > 40 || (keys_down & KEY_X)))
					s_player.is_climbing = 1;
				if (s_player.is_climbing)
				{
					s_player.ladder_top_y    = ladder_obj->bounds[4];
					s_player.ladder_bottom_y = ladder_obj->bounds[1];
				}
			}
			else
			{
				s_player.is_climbing = 0;
			}

			if (s_player.is_climbing)
			{
				float climb_speed = 300.0f * delta_seconds;
				if (abs(cpad.dy) > 15)
					s_player.position[1] += (float)cpad.dy / 156.0f * climb_speed;
				s_player.vy = 0.0f;
				if (s_player.position[1] >= s_player.ladder_top_y + 10.0f)
				{
					s_player.position[1] = s_player.ladder_top_y + PLAYER_GROUND_CLEARANCE;
					s_player.is_climbing = 0;
				}
				if (s_player.position[1] < s_player.ladder_bottom_y)
				{
					s_player.position[1] = s_player.ladder_bottom_y + PLAYER_GROUND_CLEARANCE;
					s_player.is_climbing = 0;
				}
			}
		}

		/* Saut (seulement si pas sur echelle) */
		if ((keys_down & KEY_X) && player_is_grounded())
			s_player.vy = PLAYER_JUMP_SPEED;
		player_update_vertical(delta_seconds);

		if (s_player.attack_timer > 0.0f)
			s_player.animation_state = ANIMATION_ATTACK;
		else if (s_player.vy != 0.0f
			|| (s_player.position[1] > 1.0f && !player_is_grounded()))
			s_player.animation_state = ANIMATION_JUMP;
		else if (abs(cpad.dy) > 15 || abs(cpad.dx) > 15)
			s_player.animation_state = (keys & KEY_B)
				? ANIMATION_RUN : ANIMATION_WALK;
		else
			s_player.animation_state = ANIMATION_IDLE;

		if (s_player.scene_obj_index >= 0 && (uint32_t)s_player.scene_obj_index < s_scene_object_count)
		{
			player_update_matrix(&s_scene_objects[s_player.scene_obj_index],
				s_player.position[0], s_player.position[1], s_player.position[2], s_player.yaw);
			player_apply_procedural_motion(
				&s_scene_objects[s_player.scene_obj_index]);
		}

		blend = fminf(1.0f, 8.0f * delta_seconds);
		s_cam_target_y += (s_player.position[1] - s_cam_target_y) * blend;

		cam_cos_p = cosf(s_cam_orbit_pitch);
		cam_sin_p = sinf(s_cam_orbit_pitch);
		cam_dir_x = sinf(s_cam_orbit_yaw) * cam_cos_p;
		cam_dir_y = cam_sin_p;
		cam_dir_z = cosf(s_cam_orbit_yaw) * cam_cos_p;

		target_x = s_player.position[0];
		target_y = s_cam_target_y + 130.0f;
		target_z = s_player.position[2];

		s_camera.position[0] = target_x - cam_dir_x * s_cam_orbit_dist;
		s_camera.position[1] = target_y + cam_dir_y * s_cam_orbit_dist;
		s_camera.position[2] = target_z - cam_dir_z * s_cam_orbit_dist;
		s_camera.yaw = s_cam_orbit_yaw;
		s_camera.pitch = -s_cam_orbit_pitch;
	}
	else
	{
		float forward_x, forward_z, right_x, right_z;

		if (abs(cstick.dx) > 15)
			s_camera.yaw -= ((float)cstick.dx / 156.0f) * rot_speed * delta_seconds;
		if (abs(cstick.dy) > 15)
			s_camera.pitch += ((float)cstick.dy / 156.0f) * rot_speed * delta_seconds;

		if (keys & KEY_DLEFT)
			s_camera.yaw -= rot_speed * delta_seconds;
		if (keys & KEY_DRIGHT)
			s_camera.yaw += rot_speed * delta_seconds;
		if (keys & KEY_DUP)
			s_camera.pitch += rot_speed * delta_seconds;
		if (keys & KEY_DDOWN)
			s_camera.pitch -= rot_speed * delta_seconds;

		if (s_camera.pitch > 1.4f) s_camera.pitch = 1.4f;
		if (s_camera.pitch < -1.4f) s_camera.pitch = -1.4f;

		forward_x = sinf(s_camera.yaw);
		forward_z = cosf(s_camera.yaw);
		right_x = cosf(s_camera.yaw);
		right_z = -sinf(s_camera.yaw);

		if (abs(cpad.dy) > 15)
		{
			float move = ((float)cpad.dy / 156.0f) * speed * delta_seconds;
			s_camera.position[0] += forward_x * move;
			s_camera.position[2] += forward_z * move;
		}
		if (abs(cpad.dx) > 15)
		{
			float strafe = ((float)cpad.dx / 156.0f) * speed * delta_seconds;
			s_camera.position[0] += right_x * strafe;
			s_camera.position[2] += right_z * strafe;
		}

		/* Monter / descendre : X, ZR / Y, ZL (L et R servent a la distance) */
		if ((keys & KEY_X) || (keys & KEY_ZR))
			s_camera.position[1] += speed * delta_seconds;
		if ((keys & KEY_Y) || (keys & KEY_ZL))
			s_camera.position[1] -= speed * delta_seconds;
	}
}

static void print_menu(MenuPage page, int selected, const char *message)
{
	static const char *main_entries[] = {
		"Jouer - Mission 1",
		"Nouveau jeu (aperçu)",
		"Charger (aperçu)",
		"Explorer les missions",
		"Cinematiques",
		"Options",
		"Credits",
		"Intro",
		"Quitter"
	};
	static const char *option_entries[] = {
		"Affichage",
		"Son",
		"Commandes",
		"Graphismes"
	};
	int item_count = 0;
	int row;

	printf("\x1b[1;1H");
	printf("=== Hitman: Codename 47 ===\x1b[K\n");
	switch (page)
	{
	case MENU_PAGE_MAIN:
		printf("Menu principal - navigation apercu\x1b[K\n\n");
		item_count = (int)(sizeof(main_entries) / sizeof(main_entries[0]));
		for (row = 0; row < item_count; ++row)
			printf("%c %s\x1b[K\n", row == selected ? '>' : ' ', main_entries[row]);
		break;
	case MENU_PAGE_MISSIONS:
		printf("Explorateur de missions (%d scenes)\x1b[K\n\n", s_mission_count);
		item_count = s_mission_count;
		for (row = 0; row < item_count; ++row)
			printf("%c %-34s %s\x1b[K\n", row == selected ? '>' : ' ',
				s_mission_names[row],
				s_mission_success[row] ? "[REUSSIE]" : "");
		break;
	case MENU_PAGE_CUTSCENES:
		printf("Cinematiques converties (%d)\x1b[K\n\n", s_cutscene_count);
		item_count = s_cutscene_count > 0 ? s_cutscene_count : 1;
		for (row = 0; row < item_count; ++row)
			printf("%c %-.34s\x1b[K\n", row == selected ? '>' : ' ',
				s_cutscene_count > 0 ? s_cutscene_names[row] : "Aucune scene convertie");
		break;
	case MENU_PAGE_OPTIONS:
		printf("Options - pages d'origine\x1b[K\n\n");
		item_count = (int)(sizeof(option_entries) / sizeof(option_entries[0]));
		for (row = 0; row < item_count; ++row)
			printf("%c %s\x1b[K\n", row == selected ? '>' : ' ', option_entries[row]);
		break;
	case MENU_PAGE_CREDITS:
		printf("Credits\x1b[K\n\n");
		printf("Page de credits originale (aperçu)\x1b[K\n");
		break;
	case MENU_PAGE_CUTSCENE_VIEW:
		printf("Apercu de la scene\x1b[K\n\n");
		if (selected >= 0 && selected < s_cutscene_count)
			printf("%s\x1b[K\n", s_cutscene_names[selected]);
		printf("La lecture des animations n'est pas encore geree.\x1b[K\n");
		break;
	default:
		printf("Sous-menu d'origine (aperçu)\x1b[K\n\n");
		printf("Les commandes du menu ne sont pas encore connectees.\x1b[K\n");
		break;
	}

	printf("\x1b[K\n");
	if (page == MENU_PAGE_MAIN || page == MENU_PAGE_OPTIONS
		|| page == MENU_PAGE_CUTSCENES || page == MENU_PAGE_MISSIONS)
		printf("Haut/Bas : choisir  Gauche/Droite : +-10\x1b[K\n");
	else
		printf("B : retour\x1b[K\n");
	if (page == MENU_PAGE_CUTSCENE_VIEW)
		printf("B : liste des scenes\x1b[K\n");
	else if (page == MENU_PAGE_MISSIONS)
		printf("A : charger la scene  B : menu principal\x1b[K\n");
	else
		printf("A : selectionner  B : retour\x1b[K\n");
	printf("START : quitter\x1b[K\n");
	printf("\x1b[K\n");
	printf("%.39s\x1b[K\n", message);
	printf("\x1b[K\n");
}

static void print_hud(unsigned int fps)
{
	printf("\x1b[1;1H");
	printf("=== Hitman 47 (New 3DS) ===\x1b[K\n");
	printf("Mode  : %s\x1b[K\n",
		s_camera_mode == CAMERA_MODE_THIRD_PERSON ? "[47 - 3eme pers.]" : "[Camera Libre]");
	printf("%s FPS:%u Brouillard:%s\x1b[K\n", s_mission_name, fps, s_fog_enabled ? "ON" : "OFF");
	printf("Distance : %.0f m  (L- / R+)\x1b[K\n", s_view_dist / 100.0f);
	printf("47 : %.0f %.0f %.0f\x1b[K\n",
		s_player.position[0], s_player.position[1], s_player.position[2]);
	printf("Sante : %.0f  Objectif : %s\x1b[K\n",
		s_player_health,
		s_mission_complete ? "MISSION REUSSIE"
		: s_mission_failed ? "MISSION ECHOUEE"
		: s_mission_target_alive ? "Eliminer la cible"
		: "Atteindre la sortie");
	printf("Inventaire : clefs:%d medikits:%d arme:%s/%d\x1b[K\n",
		s_inventory_keys, s_inventory_medkits,
		s_weapon_equipped ? "equipped" : "aucune", s_weapon_ammo);
	if (s_inventory_open)
		printf("Inventaire tactile : [clef:%d] [medikit:%d] [arme:%d]\x1b[K\n",
			s_inventory_keys, s_inventory_medkits, s_weapon_ammo);
	if (s_map_open)
	{
		int map_x, map_z;
		printf("Carte tactile (P=47 T=cible E=sortie)\x1b[K\n");
		for (map_z = -2; map_z <= 2; ++map_z)
		{
			char row_map[11];
			for (map_x = -2; map_x <= 2; ++map_x)
			{
				float world_x = s_player.position[0] + map_x * 600.0f;
				float world_z = s_player.position[2] + map_z * 600.0f;
				char mark = '.';
				if (map_x == 0 && map_z == 0)
					mark = 'P';
				else if (s_target_scene_object >= 0
					&& fabsf(world_x - s_scene_objects[s_target_scene_object].position[0]) < 300.0f
					&& fabsf(world_z - s_scene_objects[s_target_scene_object].position[2]) < 300.0f)
					mark = 'T';
				else if (s_exit_trigger_valid
					&& world_x >= s_exit_trigger_bounds[0] && world_x <= s_exit_trigger_bounds[3]
					&& world_z >= s_exit_trigger_bounds[2] && world_z <= s_exit_trigger_bounds[5])
					mark = 'E';
				row_map[map_x + 2] = mark;
			}
			row_map[5] = '\0';
			printf("%s\x1b[K\n", row_map);
		}
	}
	if (s_mission_message[0])
		printf("%-.48s\x1b[K\n", s_mission_message);
	printf("Objets: %lu/%lu  Tri:%lu  DC:%lu\x1b[K\n",
		(unsigned long)s_drawn_objects, (unsigned long)s_scene_object_count,
		(unsigned long)s_drawn_triangles, (unsigned long)s_draw_calls);
	printf("Modeles: %lu charges, %lu en echec\x1b[K\n",
		(unsigned long)s_models_loaded, (unsigned long)s_models_failed);
	printf("Textures: %lu ok, %lu manquantes\x1b[K\n",
		(unsigned long)s_tex_loaded, (unsigned long)s_tex_failed);
	printf("Mem GPU libre: %lu Ko\x1b[K\n\x1b[K\n",
		(unsigned long)(linearSpaceFree() / 1024));
	printf("Sol : ny=%.2f %s%s\x1b[K\n",
		s_player.ground_ny,
		s_player.on_steep_slope ? "[PENTE] " : "",
		s_player.is_climbing   ? "[ECHELLE]" : "");

	printf("SELECT: mode 47 / cam libre\x1b[K\n");
	printf("A     : brouillard on/off\x1b[K\n");
	printf("L / R : distance - / +\x1b[K\n");
	if (s_camera_mode == CAMERA_MODE_THIRD_PERSON)
	{
		printf("Pad   : deplacer 47\x1b[K\n");
		printf("B     : courir\x1b[K\n");
		printf("X     : sauter\x1b[K\n");
		printf("A     : attaque rapprochee\x1b[K\n");
		printf("C/Croix: tourner la camera\x1b[K\n");
	}
	else
	{
		printf("Pad   : se deplacer\x1b[K\n");
		printf("C     : regarder\x1b[K\n");
		printf("X/ZR  : monter   Y/ZL : descendre\x1b[K\n");
		printf("B     : turbo\x1b[K\n");
	}
	printf("START : retour au menu\x1b[K\n");
}

int main(void)
{
	bool new_3ds = false;
	u64 fps_start;
	u64 previous_frame_time;
	unsigned int frames = 0;
	unsigned int fps = 0;
	int engine_ok = 0;
	int in_menu = 1;
	int menu_scene_visible = 0;
	int selected = 0;
	int menu_return_selection = 0;
	MenuPage menu_page = MENU_PAGE_MISSIONS;
	char menu_msg[256] = "";
	int i;

	gfxInitDefault();
	consoleInit(GFX_BOTTOM, NULL);
	gfxSet3D(false);
	log_init();

	if (R_SUCCEEDED(APT_CheckNew3DS(&new_3ds)) && new_3ds)
		osSetSpeedupEnable(true);

	irrstInit();
	s_ndsp_initialized = ndspInit() == 0;
	if (s_ndsp_initialized)
	{
		ndspSetOutputMode(NDSP_OUTPUT_STEREO);
		ndspChnReset(0);
	}

	if (!C3D_Init(GPU_CMDBUF_SIZE))
	{
		snprintf(s_error, sizeof(s_error), "Impossible d'initialiser Citro3D.");
		log_message(s_error);
	}
	else
	{
		s_citro3d_initialized = 1;
		s_top_target = C3D_RenderTargetCreate(
			240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24_STENCIL8);
		if (s_top_target)
			C3D_RenderTargetSetOutput(s_top_target, GFX_TOP,
				GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

		if (!s_top_target)
		{
			snprintf(s_error, sizeof(s_error), "Impossible de creer l'ecran de rendu.");
			log_message(s_error);
		}
		else if (!scene_init())
		{
			snprintf(s_error, sizeof(s_error),
				"Impossible de charger le shader de la scene.");
			log_message(s_error);
		}
		else if (load_mission_list() == 0)
		{
			if (!s_error[0])
			{
				snprintf(s_error, sizeof(s_error),
					"Donnees introuvables : copie le paquet sur la SD.");
				log_message(s_error);
			}
		}
		else
		{
			engine_ok = 1;
			load_game_state();
			for (i = 0; i < s_mission_count; ++i)
			{
				if (strcmp(s_mission_names[i], DEFAULT_MISSION) == 0)
					selected = i;
			}
			if (s_frontend_main_available
				&& start_named_scene("Frontend_Main", FRONTEND_STATE_MAIN))
			{
				menu_page = MENU_PAGE_MAIN;
				menu_scene_visible = 1;
				selected = 0;
			}
			else
			{
				menu_page = MENU_PAGE_MISSIONS;
				menu_scene_visible = 0;
				if (s_frontend_main_available)
					snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
			}
		}
	}

	if (!engine_ok && !menu_msg[0])
		snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);

	fps_start = osGetTime();
	previous_frame_time = fps_start;

	while (aptMainLoop())
	{
		u32 keys;
		u32 keys_down;
		circlePosition cpad;
		circlePosition cstick;
		touchPosition touch;
		u64 now = osGetTime();
		float delta_seconds = (float)(now - previous_frame_time) / 1000.0f;

		if (delta_seconds > 0.1f)
			delta_seconds = 0.1f;
		previous_frame_time = now;
		++s_frame;

		hidScanInput();
		irrstScanInput();
		keys = hidKeysHeld();
		keys_down = hidKeysDown();
		hidCircleRead(&cpad);
		irrstCstickRead(&cstick);
		hidTouchRead(&touch);

		if (in_menu && menu_page == MENU_PAGE_CUTSCENE_VIEW
			&& menu_scene_visible)
			update_cutscene(delta_seconds);

		if (in_menu)
		{
			if (keys_down & KEY_START)
				break;

			if (engine_ok)
			{
				int item_count = 1;
				if (menu_page == MENU_PAGE_MAIN)
					item_count = 9;
				else if (menu_page == MENU_PAGE_MISSIONS)
					item_count = s_mission_count;
				else if (menu_page == MENU_PAGE_CUTSCENES)
					item_count = s_cutscene_count;
				else if (menu_page == MENU_PAGE_OPTIONS)
					item_count = 4;

				if (menu_page == MENU_PAGE_MAIN || menu_page == MENU_PAGE_MISSIONS
					|| menu_page == MENU_PAGE_CUTSCENES || menu_page == MENU_PAGE_OPTIONS)
				{
					if (item_count < 1)
						item_count = 1;
					if (keys_down & KEY_DDOWN)
						selected = (selected + 1) % item_count;
					if (keys_down & KEY_DUP)
						selected = (selected + item_count - 1) % item_count;
					if (keys_down & KEY_DRIGHT)
					{
						selected += 10;
						if (selected >= item_count)
							selected = item_count - 1;
					}
					if (keys_down & KEY_DLEFT)
					{
						selected -= 10;
						if (selected < 0)
							selected = 0;
					}
				}

				if (keys_down & KEY_B)
				{
					if (menu_page == MENU_PAGE_CUTSCENE_VIEW)
					{
						if (s_frontend_main_available
							&& switch_named_scene("Frontend_Main", FRONTEND_STATE_SELECT_LEVEL))
							menu_scene_visible = 1;
						else
							menu_scene_visible = 0;
						menu_page = MENU_PAGE_CUTSCENES;
					}
					else if (menu_page == MENU_PAGE_MISSIONS
						|| menu_page == MENU_PAGE_CUTSCENES
						|| menu_page == MENU_PAGE_OPTIONS
						|| menu_page == MENU_PAGE_CREDITS
						|| menu_page == MENU_PAGE_SUBPAGE)
					{
						if (s_frontend_main_available
							&& switch_named_scene("Frontend_Main", FRONTEND_STATE_MAIN))
						{
							menu_scene_visible = 1;
							menu_page = MENU_PAGE_MAIN;
							selected = menu_return_selection;
						}
						else if (menu_page == MENU_PAGE_MISSIONS)
						{
							menu_page = MENU_PAGE_MISSIONS;
							menu_scene_visible = 0;
						}
					}
					menu_msg[0] = '\0';
					printf("\x1b[2J");
					previous_frame_time = osGetTime();
					frames = 0;
					fps_start = previous_frame_time;
				}

				if ((keys_down & KEY_A) && menu_page == MENU_PAGE_MAIN)
				{
					switch (selected)
					{
					case 0:
						render_blank_frame();
						scene_unload();
						if (start_named_scene(DEFAULT_MISSION, 0))
						{
							in_menu = 0;
							menu_scene_visible = 0;
							menu_msg[0] = '\0';
						}
						else
						{
							snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
						}
						break;
					case 1:
					case 2:
					case 7:
					{
						uint32_t state = selected == 1 ? FRONTEND_STATE_NEW_GAME
							: selected == 2 ? FRONTEND_STATE_LOAD_GAME
							: FRONTEND_STATE_INTRO;
						menu_return_selection = selected;
						if (switch_named_scene("Frontend_Main", state))
						{
							menu_scene_visible = 1;
							menu_page = MENU_PAGE_SUBPAGE;
							menu_msg[0] = '\0';
						}
						else
						{
							menu_scene_visible = 0;
							snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
						}
						break;
					}
					case 3:
						menu_return_selection = selected;
						menu_page = MENU_PAGE_MISSIONS;
						selected = 0;
						if (s_frontend_main_available
							&& switch_named_scene("Frontend_Main", FRONTEND_STATE_SELECT_LEVEL))
							menu_scene_visible = 1;
						else
							menu_scene_visible = 0;
						break;
					case 4:
						menu_return_selection = selected;
						menu_page = MENU_PAGE_CUTSCENES;
						selected = 0;
						if (s_frontend_main_available
							&& switch_named_scene("Frontend_Main", FRONTEND_STATE_SELECT_LEVEL))
							menu_scene_visible = 1;
						else
							menu_scene_visible = 0;
						break;
					case 5:
						menu_return_selection = selected;
						menu_page = MENU_PAGE_OPTIONS;
						selected = 0;
						if (switch_named_scene("Frontend_Options", FRONTEND_STATE_DISPLAY))
						{
							menu_scene_visible = 1;
							menu_msg[0] = '\0';
						}
						else
						{
							menu_scene_visible = 0;
							snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
						}
						break;
					case 6:
						menu_return_selection = selected;
						menu_page = MENU_PAGE_CREDITS;
						if (switch_named_scene("Frontend_Main", FRONTEND_STATE_CREDITS))
						{
							menu_scene_visible = 1;
							menu_msg[0] = '\0';
						}
						else
							snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
						break;
					case 8:
						break;
					}
					if (selected == 8)
					{
						in_menu = 0;
						selected = 0;
						break;
					}
				}
				else if ((keys_down & KEY_A) && menu_page == MENU_PAGE_MISSIONS
					&& selected < s_mission_count)
				{
					render_blank_frame();
					scene_unload();
					if (start_mission(selected))
					{
						in_menu = 0;
						menu_scene_visible = 0;
						menu_msg[0] = '\0';
					}
					else
						snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
				}
				else if ((keys_down & KEY_A) && menu_page == MENU_PAGE_CUTSCENES
					&& selected < s_cutscene_count)
				{
					if (switch_named_scene(s_cutscene_names[selected], UINT32_MAX))
					{
						menu_scene_visible = 1;
						menu_page = MENU_PAGE_CUTSCENE_VIEW;
						menu_msg[0] = '\0';
					}
					else
						snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
				}
				else if ((keys_down & KEY_A) && menu_page == MENU_PAGE_OPTIONS)
				{
					static const uint32_t option_states[] = {
						FRONTEND_STATE_DISPLAY, FRONTEND_STATE_SOUND,
						FRONTEND_STATE_CONTROLS, FRONTEND_STATE_GRAPHICS
					};
					if (switch_named_scene("Frontend_Options", option_states[selected]))
					{
						menu_scene_visible = 1;
						menu_msg[0] = '\0';
					}
					else
					{
						menu_scene_visible = 0;
						snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
					}
				}
				else if ((keys_down & KEY_A) && menu_page == MENU_PAGE_CREDITS)
				{
					if (switch_named_scene("Frontend_Main", FRONTEND_STATE_MAIN))
					{
						menu_scene_visible = 1;
						menu_page = MENU_PAGE_MAIN;
						selected = 6;
					}
					else
					{
						menu_scene_visible = 0;
						snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
					}
				}

				if (keys_down & KEY_A)
				{
					printf("\x1b[2J");
					previous_frame_time = osGetTime();
					frames = 0;
					fps_start = previous_frame_time;
				}
			}
		}
		else
		{
			if (keys_down & KEY_START)
			{
				/*
				 * Retour au menu : on attend la fin de la derniere frame GPU
				 * (frame vide) AVANT de liberer la memoire qu'elle utilisait.
				 */
				render_blank_frame();
				scene_unload();
				in_menu = 1;
				menu_scene_visible = 0;
				menu_page = s_frontend_main_available
					? MENU_PAGE_MAIN : MENU_PAGE_MISSIONS;
				selected = menu_page == MENU_PAGE_MAIN ? 0 : selected;
				menu_msg[0] = '\0';
				if (menu_page == MENU_PAGE_MAIN
					&& start_named_scene("Frontend_Main", FRONTEND_STATE_MAIN))
					menu_scene_visible = 1;
				else if (menu_page == MENU_PAGE_MAIN)
				{
					menu_page = MENU_PAGE_MISSIONS;
					snprintf(menu_msg, sizeof(menu_msg), "%s", s_error);
				}
				printf("\x1b[2J");
			}
			else
			{
				update_play(keys, keys_down, cpad, cstick, touch, delta_seconds);
			}
		}

		++frames;
		if (now - fps_start >= 1000)
		{
			fps = (unsigned int)((u64)frames * 1000 / (now - fps_start));
			frames = 0;
			fps_start = now;
		}

		if (s_citro3d_initialized && C3D_FrameBegin(C3D_FRAME_SYNCDRAW))
		{
			if (s_top_target)
			{
				/*
				 * Chargement / liberation des modeles ICI : FrameBegin a attendu la
				 * fin de la frame precedente, donc le GPU ne lit plus les buffers
				 * qu'on libere. Avant, on le faisait pendant que le GPU dessinait
				 * encore -> textures blanches / geometrie corrompue qui clignote.
				 */
				if (!in_menu)
				{
					u32 free_mem = linearSpaceFree();
					if (free_mem < LOW_LINEAR_EVICT)
					{
						evict_far_models(4);
						evict_unreferenced_textures(4);
					}
					else if (free_mem >= LOW_LINEAR_NOSTREAM)
					{
						stream_models(1, s_view_dist);
					}
				}
				C3D_RenderTargetClear(s_top_target, C3D_CLEAR_ALL,
					CLEAR_COLOR, 0);
				C3D_FrameDrawOn(s_top_target);
				if (!in_menu || menu_scene_visible)
					scene_draw();
			}
			C3D_FrameEnd(0);
		}

		if (in_menu)
			print_menu(menu_page, selected, menu_msg);
		else
			print_hud(fps);
	}

	if (!in_menu || menu_scene_visible)
		render_blank_frame();
	scene_exit();
	stop_mission_audio();
	if (s_ndsp_initialized)
		ndspExit();
	irrstExit();

	if (s_package.file)
		fclose(s_package.file);
	free(s_package.records);
	free(s_package.strings);
	if (s_log)
		fclose(s_log);
	if (s_citro3d_initialized)
		C3D_Fini();
	gfxExit();
	return 0;
}
