/* Making meshes, for scene.c. */
#pragma once
#include "render.h"

struct build {
    struct corner *corners;
    uint32_t *indices;
    int corner_count, corner_room, index_count, index_room;
    bool failed;                        /* not enough memory: the rest does nothing */
};

struct ring { float radius, high; struct v3 colour; float glow; };      /* for build_turned */

/* What it gives is the corner's number. */
uint32_t build_corner(struct build *b, struct v3 at, struct v3 normal, struct v3 colour, float glow);
/* Turned round if its corners go the other way than their normals say. */
void build_triangle(struct build *b, uint32_t i, uint32_t j, uint32_t k);
/* A flat face with four corners, seen from the side that `out` points to. */
void build_face(struct build *b, struct v3 p, struct v3 q, struct v3 r, struct v3 s, struct v3 out, struct v3 colour, float glow);
/* A box: its middle, and half its size each way along x, y and z after a turn of `yaw` about y. */
void build_box(struct build *b, struct v3 middle, struct v3 half, float yaw, struct v3 colour, float glow);
/* As a potter makes it: rings from one end to the other, about an upright line through `at`. */
void build_turned(struct build *b, struct v3 at, const struct ring *rings, int count, int sides);
/* A ball or an egg, `rough` of its size bumpy. */
void build_blob(struct build *b, struct v3 middle, struct v3 radius, float rough, int seed, struct v3 colour, int sides);
/* Give the corners from `first` on normals that are the mean of the faces they are in, triangles from `first_index`. */
void build_smooth(struct build *b, int first, int first_index);
/* The mesh, in pieces of at most `most` triangles, so that what is not in view costs little: at most `room`
   of them. How many, or 0: not enough memory. The build is empty again. */
int build_done(struct build *b, struct mesh *to, int room, int most);

/* Random hills, 0 to 1, the same each time: from one to the next is 1. */
float build_noise(float x, float y, float z, int seed);
float build_rough_noise(float x, float y, float z, int seed);           /* with smaller ones on them */
