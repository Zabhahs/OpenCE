/*
SHADOW_STATS.C (test)

The real debug.shadow_stats (port/linux/game/shadow_stats.c): each object the
shadow pass was given is counted under the outcome that stopped it, a caster's
silhouette and receivers are counted for it alone, and a unit's line says how
far it moved since the frame before. test_shadow_stats.py takes the file
without its includes (under_test.inc).
*/

#include "harness.h"

#include <math.h>
#include <stdarg.h>

#define csmemset memset
#define TICKS_PER_SECOND 30
#define magnitude3d(v) ((real)sqrt((v)->i * (v)->i + (v)->j * (v)->j + (v)->k * (v)->k))

static real distance3d(real_point3d const *a, real_point3d const *b)
{
	real x = a->x - b->x, y = a->y - b->y, z = a->z - b->z;

	return (real)sqrt(x * x + y * y + z * z);
}

/* the world: objects of index 0..15, a biped (a unit) or a weapon */
enum { _object_type_biped, _object_type_vehicle, _object_type_weapon };
enum { _object_mask_unit = FLAG(_object_type_biped) | FLAG(_object_type_vehicle) };
struct object_datum { struct { long type; real_point3d bounding_sphere_center; } object; };
static struct object_datum objects[16];
#define object_get(object_index) (&objects[(object_index) & 15])
static void object_get_velocities(long object_index, real_vector3d *velocity, real_vector3d *angular)
{
	(void)object_index;
	(void)angular;
	velocity->i = 0.25f;
	velocity->j = 0.0f;
	velocity->k = 0.0f;
}

static struct { long frame_index; } render;
static long game_time;
static long game_time_get(void) { return game_time; }

static int enabled = 1;
int config_boolean(const char *name) { return strcmp(name, "debug.shadow_stats") == 0 && enabled; }
unsigned long config_changes(void) { return 1; }

/* the log: its lines, one after another */
static char log_text[8192];
void platform_log(char const *format, ...)
{
	va_list arguments;
	size_t length = strlen(log_text);

	va_start(arguments, format);
	vsnprintf(log_text + length, sizeof(log_text) - length, format, arguments);
	va_end(arguments);
	length = strlen(log_text);
	if (length + 1 < sizeof(log_text))
		strcat(log_text, "\n");
}

#include "under_test.inc"

/* a caster the rasterizer draws: parts of its silhouette, receiver triangles */
static void cast(long object_index, long parts, long triangles)
{
	long part;

	shadow_stats_shadow_begin();
	for (part = 0; part < parts; part++)
		shadow_stats_silhouette_part();
	if (triangles)
		shadow_stats_receivers(triangles);
	shadow_stats_object(object_index, TRUE, 100.0f, 0.5f);
}

int main(int argc, char **argv)
{
	const char *case_name = argc > 1 ? argv[1] : "";
	long index;

	for (index = 0; index < 16; index++)
		objects[index].object.type = _object_type_weapon;

	/* one object of each outcome in a frame logged, and one more given
	after a drawn caster without a shadow of its own: the frame's line
	counts each once */
	CASE("outcomes")
	{
		render.frame_index = 1;
		game_time = 30;
		shadow_stats_object(1, TRUE, 20.0f, 0.5f);
		shadow_stats_object(2, TRUE, 100.0f, 0.1f);
		shadow_stats_object(3, TRUE, 100.0f, 0.5f);
		cast(4, 0, 0);
		cast(5, 3, 0);
		cast(6, 3, 12);
		shadow_stats_object(7, FALSE, 0.0f, 0.0f);
		shadow_stats_object(8, TRUE, 100.0f, 0.5f);
		render.frame_index = 2;
		shadow_stats_object(1, FALSE, 0.0f, 0.0f);
		CHECK(strstr(log_text, "shadows: frame 1: 1 drawn, 1 no receivers, 1 no silhouette, 2 not begun, "
			"1 too light, 1 too small, 1 ineligible\n") != NULL, "the frame's line is wrong:\n%s", log_text);
		return 0;
	}
	/* a unit that walked half a unit since the frame before, drawn */
	CASE("unit-line")
	{
		objects[9].object.type = _object_type_biped;
		render.frame_index = 1;
		game_time = 30;
		cast(9, 2, 40);
		render.frame_index = 2;
		game_time = 60;
		objects[9].object.bounding_sphere_center.x = 0.5f;
		log_text[0] = '\0';
		cast(9, 2, 40);
		CHECK(strstr(log_text, "shadows: unit 00000009 drawn: 100 pixels, darkness 0.50, speed 0.250, moved 0.500; "
			"2 silhouette parts, 1 receiver draws of 40 triangles\n") != NULL, "the unit's line is wrong:\n%s", log_text);
		return 0;
	}
	/* off: nothing logged */
	CASE("disabled")
	{
		enabled = 0;
		objects[9].object.type = _object_type_biped;
		render.frame_index = 1;
		game_time = 30;
		cast(9, 2, 40);
		render.frame_index = 2;
		cast(9, 2, 40);
		CHECK(log_text[0] == '\0', "logged while off:\n%s", log_text);
		return 0;
	}
	fprintf(stderr, "unknown case '%s'\n", case_name);
	return 2;
}
