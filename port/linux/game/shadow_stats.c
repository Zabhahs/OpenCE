/*
SHADOW_STATS.C

debug.shadow_stats: what the object shadow pass did with each object it was
given, logged for one frame a second of game time, to tell from a device's
log why an object casts no shadow on the floor.

The pass (source/render/render_objects.c, render_object) leaves an object
out for being the first-person camera, shadowless or invisible, too small on
the screen (OBJECT_SHADOW_MINIMUM_PIXELS) or too lightly shadowed
(OBJECT_SHADOW_MINIMUM_DARKNESS). One it casts is drawn into the shadow map
(its silhouette: the parts with a model shader) and projected onto the
structure's surfaces near it (its receivers), unless the rasterizer is not
drawing shadows. A line sums the frame; a line for each unit (a character)
gives its size, darkness, speed and how far it moved since the frame before,
so a unit that walks and casts nothing can be told from one that stands.
*/

#include "cseries.h"
#include "math/real_math.h"
#include "game/game.h"
#include "objects/objects.h"
#include "render/render.h"

/* port/linux/src/port_config.c */
int config_boolean(const char *name);
unsigned long config_changes(void);
void platform_log(char const *format, ...);

/* ---------- constants */

enum
{
	_shadow_outcome_ineligible, /* first-person camera, shadowless or invisible */
	_shadow_outcome_small,
	_shadow_outcome_light,
	_shadow_outcome_not_begun, /* the rasterizer draws no shadows */
	_shadow_outcome_no_silhouette,
	_shadow_outcome_no_receivers,
	_shadow_outcome_drawn,
	NUMBER_OF_SHADOW_OUTCOMES
};

/* units given a line each, at most, in a frame logged */
#define MAXIMUM_LOGGED_UNITS 12
/* the objects whose centers are kept, by absolute index */
#define MAXIMUM_TRACKED_OBJECTS 2048

/* ---------- globals */

static char const *const outcome_names[NUMBER_OF_SHADOW_OUTCOMES] =
	{ "ineligible", "small", "light", "not_begun", "no_silhouette", "no_receivers", "drawn" };

static struct
{
	/* the caster the rasterizer is drawing: since its shadow began */
	boolean begun;
	long silhouette_parts;
	long receiver_draws;
	long receiver_triangles;
	/* the frame the counts are of, and whether it is logged */
	long frame_index;
	boolean logging;
	long logged_second;
	long counts[NUMBER_OF_SHADOW_OUTCOMES];
	long logged_units;
	/* each object's center in the frame it was last considered in */
	real_point3d centers[MAXIMUM_TRACKED_OBJECTS];
	long center_frames[MAXIMUM_TRACKED_OBJECTS];
} shadow_stats = { 0 };

/* ---------- private code */

static boolean shadow_stats_enabled(void)
{
	static int enabled;
	static unsigned long read_at = (unsigned long)-1;

	if (read_at != config_changes())
	{
		read_at = config_changes();
		enabled = config_boolean("debug.shadow_stats");
	}
	return enabled != 0;
}

static void shadow_stats_counts_log(void)
{
	platform_log("shadows: frame %ld: %ld drawn, %ld no receivers, %ld no silhouette, %ld not begun, "
		"%ld too light, %ld too small, %ld ineligible",
		shadow_stats.frame_index,
		shadow_stats.counts[_shadow_outcome_drawn],
		shadow_stats.counts[_shadow_outcome_no_receivers],
		shadow_stats.counts[_shadow_outcome_no_silhouette],
		shadow_stats.counts[_shadow_outcome_not_begun],
		shadow_stats.counts[_shadow_outcome_light],
		shadow_stats.counts[_shadow_outcome_small],
		shadow_stats.counts[_shadow_outcome_ineligible]);
}

/* the counts of a new frame (render.frame_index), the last one's logged if
it was to be */
static void shadow_stats_frame(void)
{
	long second;

	if (shadow_stats.frame_index == render.frame_index)
		return;
	if (shadow_stats.logging)
		shadow_stats_counts_log();
	shadow_stats.frame_index = render.frame_index;
	csmemset(shadow_stats.counts, 0, sizeof(shadow_stats.counts));
	shadow_stats.logged_units = 0;
	second = game_time_get() / TICKS_PER_SECOND;
	shadow_stats.logging = second != shadow_stats.logged_second;
	if (shadow_stats.logging)
		shadow_stats.logged_second = second;
}

/* ---------- public code */

/* the rasterizer begins a shadow (rasterizer_xbox_shadows.c) */
void shadow_stats_shadow_begin(void)
{
	shadow_stats.begun = TRUE;
	shadow_stats.silhouette_parts = 0;
	shadow_stats.receiver_draws = 0;
	shadow_stats.receiver_triangles = 0;
}

/* ... draws a part of the caster's silhouette into the shadow map */
void shadow_stats_silhouette_part(void)
{
	shadow_stats.silhouette_parts++;
}

/* ... projects the map onto this many triangles of the structure */
void shadow_stats_receivers(long triangle_count)
{
	shadow_stats.receiver_draws++;
	shadow_stats.receiver_triangles += triangle_count;
}

/* the shadow pass is done with an object (render_objects.c, render_object):
eligible if it got past the first early-outs, with the size and darkness
the next ones compared (or none) */
void shadow_stats_object(long object_index, int eligible, float level_of_detail_pixels, float shadow_darkness)
{
	struct object_datum *object;
	long outcome;
	long absolute_index;
	real moved = -1.0f;

	if (!shadow_stats_enabled())
	{
		shadow_stats.begun = FALSE;
		return;
	}
	shadow_stats_frame();
	if (!eligible)
		outcome = _shadow_outcome_ineligible;
	else if (!(level_of_detail_pixels > 30.0f))
		outcome = _shadow_outcome_small;
	else if (!(shadow_darkness > 0.19f))
		outcome = _shadow_outcome_light;
	else if (!shadow_stats.begun)
		outcome = _shadow_outcome_not_begun;
	else if (!shadow_stats.silhouette_parts)
		outcome = _shadow_outcome_no_silhouette;
	else if (!shadow_stats.receiver_triangles)
		outcome = _shadow_outcome_no_receivers;
	else
		outcome = _shadow_outcome_drawn;
	shadow_stats.counts[outcome]++;

	object = object_get(object_index);
	absolute_index = DATUM_INDEX_TO_ABSOLUTE_INDEX(object_index);
	if (absolute_index >= 0 && absolute_index < MAXIMUM_TRACKED_OBJECTS)
	{
		real_point3d *center = &shadow_stats.centers[absolute_index];

		if (shadow_stats.center_frames[absolute_index] == render.frame_index - 1)
			moved = distance3d(center, &object->object.bounding_sphere_center);
		*center = object->object.bounding_sphere_center;
		shadow_stats.center_frames[absolute_index] = render.frame_index;
	}

	if (shadow_stats.logging && TEST_FLAG(_object_mask_unit, object->object.type) &&
		shadow_stats.logged_units < MAXIMUM_LOGGED_UNITS)
	{
		real_vector3d velocity;

		shadow_stats.logged_units++;
		object_get_velocities(object_index, &velocity, NULL);
		platform_log("shadows: unit %08lx %s: %.0f pixels, darkness %.2f, speed %.3f, moved %.3f; "
			"%ld silhouette parts, %ld receiver draws of %ld triangles",
			(unsigned long)object_index, outcome_names[outcome],
			eligible ? level_of_detail_pixels : 0.0f, eligible ? shadow_darkness : 0.0f,
			magnitude3d(&velocity), moved,
			shadow_stats.begun ? shadow_stats.silhouette_parts : 0L,
			shadow_stats.begun ? shadow_stats.receiver_draws : 0L,
			shadow_stats.begun ? shadow_stats.receiver_triangles : 0L);
	}
	shadow_stats.begun = FALSE;
}
