/* The 3D renderer: triangles, light, shadows, sky and sea, all by the processor.

   A frame goes through these steps, each of them on all threads:

     1. shadows    the scene as the sun sees it: only how near things are
     2. triangles  every corner to its place on the screen, and each triangle into the
                   list of every tile (a square of the screen) that it touches
     3. tiles      a tile at a time: first which triangle is in front at each pixel, and
                   then the light on what is seen, once for each pixel

   main.c and scene.c do not know how it works, so another renderer, such as one on a
   graphics card, can have the same functions. */
#pragma once
#include "vector.h"

struct corner {
    struct v3 at, normal, colour;       /* colours are linear: 0.5 is half the light */
    float glow;                         /* how much light of its own it gives */
};

struct mesh {
    struct corner *corners;
    uint32_t *indices;                  /* three a triangle, anticlockwise as seen from outside */
    int corner_count, triangle_count;
    struct v3 middle;                   /* all of it is within `radius` of this */
    float radius;
};

/* A mesh somewhere: turned by the columns of `turn`, made `size` times as large, moved to `at`. */
struct draw {
    const struct mesh *mesh;
    struct v3 turn[3], at;
    float size;
};

struct view {
    struct v3 eye, right, up, forward;  /* the camera; the last three are at right angles, of length 1 */
    float zoom;                         /* 1: it sees 90 degrees from top to bottom; 2: half as much */
    float seconds;                      /* for clouds and waves */
    struct v3 light, light_colour;      /* where the sun or moon is, and its light */
    struct v3 sun;                      /* where the sun itself is: also below the horizon */
    struct v3 zenith, horizon;          /* the sky's colours */
    struct v3 glare;                    /* around the sun */
    float night;                        /* 0 by day, 1 at night: lamps, stars, and the aurora */
    struct v3 middle;                   /* everything that has a shadow is */
    float reach;                        /*   within `reach` of this */
    float sea;                          /* how high the sea is */
};

struct quality {
    int shadows;                        /* pixels across the shadows' picture, or 0: none */
    int samples;                        /* in a pixel, each way: 1, or 2 for smooth edges */
    bool relief;                        /* small bumps on what is rough */
    int cloud_layers;                   /* how fine the clouds are */
    int aurora_steps;                   /* 0: none */
};

struct render_counts { int triangles, drawn; };         /* in view; and those that face us */

struct pool;
struct renderer;

/* For pictures of width x height. `pool` stays the caller's. NULL: not enough memory. */
struct renderer *render_new(int width, int height, const struct quality *q, struct pool *pool);
void render_free(struct renderer *r);

/* One picture: 0x00RRGGBB, `pitch` pixels from row to row. False: not enough memory. */
bool render_frame(struct renderer *r, const struct view *v, const struct draw *draws, int count,
                  uint32_t *out, int pitch, struct render_counts *counts);
