/* SPDX-FileCopyrightText: 2026 ProCam Contributors
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * quirc (src/3rdparty/quirc, ISC, licenses/quirc-ISC.txt) as one unit,
 * built without its assertions: they check the flood fill's internal
 * state, and a failed one must not take the camera down with it.
 */
#ifndef NDEBUG
#define NDEBUG
#endif
/* Room for every candidate region of a busy frame (the default, 254, runs
 * out on textured backgrounds before the scan reaches the code); 16-bit
 * region labels, so 2 bytes per pixel. Internal to quirc: quirc.h is the
 * same either way. */
#define QUIRC_MAX_REGIONS 65534
/* Its sign comparisons and unused callback parameters are harmless. */
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "3rdparty/quirc/quirc.c"
#include "3rdparty/quirc/identify.c"
#include "3rdparty/quirc/decode.c"
#include "3rdparty/quirc/version_db.c"

/* Codes with round finder patterns (Samsung's "share Wi-Fi" screen and
 * many styled codes): quirc finds the rings, but it takes each pattern's
 * orientation from the four extreme points of the ring, which on a circle
 * lie anywhere, so the patterns never group into a grid (or into a skewed
 * one that fails its error correction). Such codes often draw the
 * alignment pattern in dots as well, which quirc's grid fit leans on.
 *
 * procam_quirc_group_round() runs after quirc_end() when nothing decoded:
 * every three patterns that form the corner of a code (a right angle, two
 * equal sides, similar sizes) give a grid from their centres alone, whose
 * four outer corners are then moved about to fit the timing patterns,
 * finder and alignment patterns (quirc's fitness_all) and the modules
 * themselves best, which also finds the perspective. Returns the number of grids added; they follow
 * the existing ones.
 */
struct procam_centroid {
	double sx, sy, n;
};

static void procam_centroid_span(void *user_data, int y, int left, int right)
{
	struct procam_centroid *c = (struct procam_centroid *)user_data;
	const double n = right - left + 1;

	c->sx += n * (left + right) * 0.5;
	c->sy += n * y;
	c->n += n;
}

struct procam_cap {
	double x, y;	/* ring centroid */
	double r;	/* half the pattern's side */
};

static int procam_cap_geometry(struct quirc *q, int index, struct procam_cap *out)
{
	const struct quirc_capstone *cap = &q->capstones[index];
	const struct quirc_region *ring = &q->regions[cap->ring];
	struct procam_centroid c = {0, 0, 0};
	double d = 0;
	int i;

	/* Recolour the ring to black and back, as find_region_corners does. */
	flood_fill_seed(q, ring->seed.x, ring->seed.y, cap->ring,
			QUIRC_PIXEL_BLACK, procam_centroid_span, &c);
	flood_fill_seed(q, ring->seed.x, ring->seed.y, QUIRC_PIXEL_BLACK,
			cap->ring, NULL, NULL);
	if (c.n <= 0)
		return 0;
	out->x = c.sx / c.n;
	out->y = c.sy / c.n;
	for (i = 0; i < 4; i++)
		d += hypot(cap->corners[i].x - out->x, cap->corners[i].y - out->y);
	d /= 4;
	/* The extreme points are the corners of a square ring (at side/sqrt 2
	 * from the centre) but lie on a round one (at side/2). A square ring
	 * covers 24/49 of its square, a round one (pi/4)(24/49): about 1.0
	 * and 1.5 times d squared. */
	out->r = ring->count > 1.25 * d * d ? d : d / sqrt(2.0);
	return out->r >= 1.0;
}

static void procam_set_grid(struct quirc_grid *qr, const double *rect)
{
	struct quirc_point p[4];
	int i;

	for (i = 0; i < 4; i++) {
		p[i].x = (int)lround(rect[2 * i]);
		p[i].y = (int)lround(rect[2 * i + 1]);
	}
	perspective_setup(qr->c, p, qr->grid_size, qr->grid_size);
}

static int procam_dark(const struct quirc *q, const quirc_float_t *c,
		       double u, double v)
{
	struct quirc_point p;

	perspective_map(c, u, v, &p);
	if (p.y < 0 || p.y >= q->h || p.x < 0 || p.x >= q->w)
		return 0;
	return q->pixels[p.y * q->w + p.x] != QUIRC_PIXEL_WHITE;
}

/* How well the grid sits on the modules: dark samples about the middle of
 * each cell count for it, dark cell corners against it. Dots (and square
 * modules) are dark in the middle; between dots, where a grid shifted by
 * half a module puts its centres, it is light. Every cell, or every
 * other one on big codes. */
static int procam_grid_contrast(const struct quirc *q, int index)
{
	const struct quirc_grid *qr = &q->grids[index];
	static const double o[3] = {0.3, 0.5, 0.7};
	const int stride = qr->grid_size > 61 ? 2 : 1;
	int score = 0;
	int x, y, i, j;

	for (y = 0; y < qr->grid_size; y += stride)
		for (x = 0; x < qr->grid_size; x += stride) {
			for (i = 0; i < 3; i++)
				for (j = 0; j < 3; j++)
					score += procam_dark(q, qr->c, x + o[j], y + o[i]);
			score -= 4 * procam_dark(q, qr->c, x, y);
		}
	return score;
}

static int procam_fitness(const struct quirc *q, int index)
{
	return fitness_all(q, index) + procam_grid_contrast(q, index);
}

/* Grid from the centres of the patterns at grid (3.5, 3.5) (b), towards
 * +u (c) and +v (a); then hill-climbing on the outer corners. */
static void procam_fit_grid(struct quirc *q, int index, const struct procam_cap *a,
			    const struct procam_cap *b, const struct procam_cap *c,
			    double module)
{
	struct quirc_grid *qr = &q->grids[index];
	const double span = qr->grid_size - 7;
	const double ux = (c->x - b->x) / span, uy = (c->y - b->y) / span;
	const double vx = (a->x - b->x) / span, vy = (a->y - b->y) / span;
	const double ox = b->x - 3.5 * (ux + vx), oy = b->y - 3.5 * (uy + vy);
	const double n = qr->grid_size;
	double rect[8] = {
		ox, oy,
		ox + n * ux, oy + n * uy,
		ox + n * (ux + vx), oy + n * (uy + vy),
		ox + n * vx, oy + n * vy
	};
	double step = module;
	int best, pass, i;

	procam_set_grid(qr, rect);
	best = procam_fitness(q, index);
	for (pass = 0; pass < 6; step *= 0.5, pass++) {
		/* At each step size, until no move helps (at most 8 rounds). */
		int improved = 1, round;

		for (round = 0; improved && round < 8; round++)
		for (improved = 0, i = 0; i < 16; i++) {
			const int j = i >> 1;
			const double old = rect[j];
			int test;

			rect[j] = old + ((i & 1) ? step : -step);
			procam_set_grid(qr, rect);
			test = procam_fitness(q, index);
			if (test > best) {
				best = test;
				improved = 1;
			} else {
				rect[j] = old;
			}
		}
	}
	procam_set_grid(qr, rect);
}

static void procam_record_round_grid(struct quirc *q, int a, int b, int c,
				     const struct procam_cap *caps, int grid_size)
{
	struct quirc_grid *qr;
	int i;

	if (q->num_grids >= QUIRC_MAX_GRIDS || grid_size < 21 || grid_size > 177)
		return;
	/* A-B-C clockwise on screen, as record_qr_grid() has them. */
	if ((caps[b].x - caps[a].x) * -(caps[c].y - caps[a].y)
	    + (caps[b].y - caps[a].y) * (caps[c].x - caps[a].x) > 0) {
		const int swap = a;

		a = c;
		c = swap;
	}
	qr = &q->grids[q->num_grids];
	memset(qr, 0, sizeof(*qr));
	qr->caps[0] = a;
	qr->caps[1] = b;
	qr->caps[2] = c;
	qr->align_region = -1;
	qr->grid_size = grid_size;
	for (i = 0; i < 3; i++)
		q->capstones[qr->caps[i]].qr_grid = q->num_grids;
	procam_fit_grid(q, q->num_grids, &caps[a], &caps[b], &caps[c],
			(caps[a].r + caps[b].r + caps[c].r) / 3.0 * 2.0 / 7.0);
	q->num_grids++;
}

int procam_quirc_group_round(struct quirc *q)
{
	struct procam_cap caps[QUIRC_MAX_CAPSTONES];
	int ok[QUIRC_MAX_CAPSTONES];
	const int first = q->num_grids;
	const int n = q->num_capstones;
	int i, j, k;

	for (i = 0; i < n; i++)
		ok[i] = procam_cap_geometry(q, i, &caps[i]);

	for (i = 0; i < n; i++)
	for (j = i + 1; j < n; j++)
	for (k = j + 1; k < n; k++) {
		const int t[3] = {i, j, k};
		int best = -1;
		double best_cos = 0.4;
		double rmin, rmax, module, modules;
		int a, b, c, m, version;

		if (!ok[i] || !ok[j] || !ok[k])
			continue;
		/* The corner pattern: a right angle between two equal sides. */
		for (m = 0; m < 3; m++) {
			const struct procam_cap *pb = &caps[t[m]];
			const struct procam_cap *pa = &caps[t[(m + 1) % 3]];
			const struct procam_cap *pc = &caps[t[(m + 2) % 3]];
			const double ax = pa->x - pb->x, ay = pa->y - pb->y;
			const double cx = pc->x - pb->x, cy = pc->y - pb->y;
			const double la = hypot(ax, ay), lc = hypot(cx, cy);
			double cosine;

			if (la < 3.5 * pb->r || lc < 3.5 * pb->r
			    || la > 1.4 * lc || lc > 1.4 * la)
				continue;
			cosine = fabs(ax * cx + ay * cy) / (la * lc);
			if (cosine < best_cos) {
				best_cos = cosine;
				best = m;
			}
		}
		if (best < 0)
			continue;
		b = t[best];
		a = t[(best + 1) % 3];
		c = t[(best + 2) % 3];
		rmin = rmax = caps[a].r;
		for (m = 0; m < 3; m++) {
			rmin = fmin(rmin, caps[t[m]].r);
			rmax = fmax(rmax, caps[t[m]].r);
		}
		if (rmax > 1.6 * rmin)
			continue;
		/* Size from the patterns' spacing in modules (7 per pattern). */
		module = (caps[a].r + caps[b].r + caps[c].r) / 3.0 * 2.0 / 7.0;
		modules = (hypot(caps[a].x - caps[b].x, caps[a].y - caps[b].y)
			   + hypot(caps[c].x - caps[b].x, caps[c].y - caps[b].y))
			  / 2.0 / module + 7.0;
		version = (int)lround((modules - 17.0) / 4.0);
		if (version < 1)
			version = 1;
		procam_record_round_grid(q, a, b, c, caps, 4 * version + 17);
	}
	return q->num_grids - first;
}
