/* The islands, what is on them, and the flight over them. */
#pragma once
#include "render.h"

#define SCENE_PARTS 6
#define SCENE_PART_SECONDS 10           /* how long each part of the flight is */
#define SCENE_SECONDS (SCENE_PARTS * SCENE_PART_SECONDS)

struct scene;

/* detail: 0, 1 or 2: how many triangles things have. NULL: not enough memory. */
struct scene *scene_new(int detail);
void scene_free(struct scene *s);

/* What there is to see `seconds` after the flight began. The draws stay the scene's. */
void scene_at(struct scene *s, float seconds, struct view *view, const struct draw **draws, int *count);
const char *scene_part_name(int part);
