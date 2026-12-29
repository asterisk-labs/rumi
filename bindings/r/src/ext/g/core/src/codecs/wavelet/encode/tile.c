// The encoder of a tile. wv_encode, at the end of this file, codes it with some
// choices and some steps, and keeps the smallest tile whose error is not above
// the one asked for. It does not try them all, so a smaller one may exist.
//
// The error follows from the quantization step. What a step costs depends on
// some choices, which are whether the bands are aligned (align.c), how the
// references predict them (predict.c), which matrices mix them and how many
// classes these have (mix.c). The search goes in this order.
//
// 1. rough_curve guesses the error of every step from the size of the
//    coefficients, without coding anything. It gives the step to begin with.
// 2. choose_plan codes the tile a few times at that step, with little effort,
//    and keeps the choices that cost least. That is the plan.
// 3. close_in codes the plan in full, measures the error of the pixels that the
//    decoder will give, and moves the step to bring that error just under the
//    one asked for.
// 4. go_down takes finer steps when all of those came out above it.
//
// Every tile coded on the way is a trial, and trial.c makes them. Those of
// choose_plan are quick, and those of close_in and go_down are full. These two
// work with natural logarithms of the step and of the error, which grow side by
// side.

#include "algebra.h"
#include "trial.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// A quick trial ranks the choices, a full one makes the tile
static const wve_effort QUICK = {.sweeps = 1};
static const wve_effort FULL = {.sweeps = 4,
                                .rounds = 2,
                                .roundSweeps = 2,
                                .ownFilters = 1,
                                .fillRounds = 40};

// the rough curve of the error against the step
//
// A coefficient under LOST_UNDER steps becomes 0, and its square is the error.
// Any other one leaves a 16th of the squared step. A plain quantizer would
// leave a 12th, the trellis does better. So a histogram of the squares gives
// the error of all the steps at once.

#define LOST_UNDER .62
#define KEPT_ERROR .0625
#define FINEST_STEP .5    // the curve goes from this step
#define STEP_RANGE 120000 // to one so many times larger
#define POINTS 600
#define BINS 32768 // of the squares, 64 for every power of two

typedef struct {
  double step[POINTS], error[POINTS]; // both grow
} curve;

// The value of y where x, which grows, is at
static double interpolate(const double *x, const double *y, double at) {
  int i = 1;
  if (at <= x[0])
    return y[0];
  if (at >= x[POINTS - 1])
    return y[POINTS - 1];
  while (x[i] < at)
    ++i;
  return y[i - 1] + (y[i] - y[i - 1]) * (at - x[i - 1]) / (x[i] - x[i - 1]);
}

// The exponent and the first 6 bits after the point
static uint32_t bin_of(float square) {
  uint32_t bits;
  memcpy(&bits, &square, sizeof(bits));
  return bits >> 17;
}

// The wavelet of the principal components of a variant, which stand in for the
// components that mix.c will find. room is as large as coef.
static int transform_components(float *coef, float *room,
                                const wve_variant *variant, int depths) {
  const wve_source *source = variant->source;
  const int bands = source->bands;
  const size_t area = source->area;
  double covariance[WV_MAX_BANDS * WV_MAX_BANDS];
  double components[WV_MAX_BANDS * WV_MAX_BANDS], variance[WV_MAX_BANDS];
  for (int b = 0; b < bands; ++b) {
    const float mean = (float)variant->mean[b];
    for (size_t i = (size_t)b * area; i < (size_t)(b + 1) * area; ++i)
      coef[i] = variant->signal[i] - mean;
  }
  wve_gram(covariance, coef, area, bands, area);
  wve_eigen(components, variance, covariance, bands);
  wve_apply(room, area, components, bands, bands, coef, area, area);
  return wve_wave(coef, room, bands, source->paddedRows, source->paddedCols,
                  depths);
}

// Adds the squares of all the coefficients to their bins, each with the weight
// that it has in the error of the pixels
static void count_squares(double *sum, uint32_t *count, const float *coef,
                          const wve_source *source, int depths) {
  double gain[WV_MAX_DEPTHS + 1][3];
  wve_wave_gains(gain, depths);
  for (int i = 0; i <= depths; ++i) { // the low band and then every depth
    const int halvings = i ? depths + 1 - i : depths;
    const size_t values =
        (size_t)source->bands * (source->area >> (2 * halvings));
    for (int s = 0; s < (i ? 3 : 1); ++s) {
      const float g = (float)gain[i][s];
      for (size_t k = 0; k < values; ++k, ++coef) {
        const float square = *coef * g * (*coef * g);
        const uint32_t bin = bin_of(square);
        sum[bin] += square;
        ++count[bin];
      }
    }
  }
}

// The curve from the histogram of all the coefficients. The error is the mean
// over the pixels with data. The guess is off by a little that follows the
// ratio of step and error, and the line that corrects it was fitted to tiles
// that no published result uses.
static void guess_errors(curve *c, const double *sum, const uint32_t *count,
                         double coefficients, double pixels) {
  double lost = 0, kept = coefficients, top = -1e9;
  uint32_t bin = 0;
  for (int i = 0; i < POINTS; ++i) {
    const double step = FINEST_STEP * pow(STEP_RANGE, i / (POINTS - 1.));
    const uint32_t end =
        bin_of((float)(LOST_UNDER * step * (LOST_UNDER * step)));
    double error, ratio;
    for (; bin < end; ++bin) {
      lost += sum[bin];
      kept -= count[bin];
    }
    error = .5 * log((lost + kept * KEPT_ERROR * step * step) / pixels + 1e-9);
    ratio = log(step) - error;
    ratio = ratio < 1.2 ? 1.2 : ratio > 6 ? 6 : ratio;
    error += .0738 * ratio - .2098;
    top = error > top ? error : top;
    c->step[i] = log(step);
    c->error[i] = top + 1e-9 * i; // always grows, so it can be read both ways
  }
}

static int rough_curve(curve *c, const wve_variant *variant) {
  const wve_source *source = variant->source;
  const int depths =
      wv_min(wv_max_depths(source->paddedRows, source->paddedCols), 5);
  const size_t all = (size_t)source->bands * source->area;
  float *coef = malloc(2 * all * sizeof(*coef));
  double *sum = calloc(BINS, sizeof(*sum));
  uint32_t *count = calloc(BINS, sizeof(*count));
  int e = WV_MEMORY;
  if (coef != NULL && sum != NULL && count != NULL)
    e = transform_components(coef, coef + all, variant, depths);
  if (e == WV_OK) {
    count_squares(sum, count, coef, source, depths);
    guess_errors(c, sum, count, (double)all, (double)source->dataCount);
  }
  free(coef);
  free(sum);
  free(count);
  return e;
}

// the plan

#define USUAL_NOISE .15 // the noise floors of mix.c that are worth a try
#define LOW_NOISE .07
#define HIGH_NOISE .3

typedef struct {
  wve_source source;
  wve_variant variants[2]; // the bands where they came, and aligned
  int numVariants;
  const wve_variant *variant; // the one of the plan
  wve_buffers buffers;
  // Each trial has its own bytes. They change roles by swapping the pointers,
  // so that no bytes are copied.
  wve_trial trials[3];
  wve_trial *plan;    // the choices that cost least
  wve_trial *current; // the one that is being made
  wve_trial *best;    // the smallest full one under the error, size 0 for none
} coder;

static void swap(wve_trial **a, wve_trial **b) {
  wve_trial *trial = *a;
  *a = *b;
  *b = trial;
}

// Starts a trial with the matrices for a step. *found is 0 when that many
// classes cannot be told apart.
static int start_trial(wve_trial *trial, const wve_variant *variant,
                       double step, int classes, double noiseFloor,
                       int *found) {
  trial->tile = variant->tile;
  wve_trial_step(trial, variant, step);
  trial->classesAsked = classes;
  trial->noiseFloor = noiseFloor;
  return wve_choose_matrices(&trial->tile, &trial->mix, trial->classMix, found,
                             variant->stats, trial->step, classes, noiseFloor);
}

// Makes a quick trial of some choices, which become the plan when they cost
// less. Without as many classes it takes one when needed is set, or gives up.
static int try_choices(coder *c, const wve_variant *variant, double step,
                       int classes, double noiseFloor, int needed) {
  int found = 0;
  int e = start_trial(c->current, variant, step, classes, noiseFloor, &found);
  if (e == WV_OK && !found && needed)
    e = start_trial(c->current, variant, step, 1, noiseFloor, &found);
  if (e != WV_OK || !found)
    return e;
  e = wve_code_trial(c->current, variant, &QUICK, &c->buffers);
  if (e == WV_OK && c->current->cost < c->plan->cost) {
    swap(&c->current, &c->plan);
    c->variant = variant;
  }
  return e;
}

// Both variants with four classes, and then the better one with more and with
// fewer. This takes for granted that the cost has one lowest point, so it stops
// going one way when the cost grows. The noise floor comes last, in the same
// way.
static int choose_plan(coder *c, double step) {
  const int many = c->source.bands > 1; // one band needs no matrix
  int e = WV_OK;
  c->plan->cost = HUGE_VAL;
  for (int i = 0; i < c->numVariants && e == WV_OK; ++i)
    e = try_choices(c, &c->variants[i], step, 4, USUAL_NOISE, 1);
  if (e == WV_OK && many)
    e = try_choices(c, c->variant, step, 8, USUAL_NOISE, 0);
  if (e == WV_OK && many && c->plan->classesAsked != 8)
    e = try_choices(c, c->variant, step, 1, USUAL_NOISE, 0);
  if (e == WV_OK && (!many || c->plan->classesAsked < 4))
    e = try_choices(c, c->variant, step, 0, USUAL_NOISE, 0);
  if (e == WV_OK)
    e = try_choices(c, c->variant, step, c->plan->classesAsked, LOW_NOISE, 0);
  if (e == WV_OK && c->plan->noiseFloor > LOW_NOISE)
    e = try_choices(c, c->variant, step, c->plan->classesAsked, HIGH_NOISE, 0);
  return e;
}

// the step that meets the error

// Steps and errors are logarithms here, so a difference is a proportion
#define MOST_STEPS 8     // that close_in tries
#define TOLERANCE 0.002  // an error so little under the target is good
#define FAR_STEP 0.25    // from the step of the matrices, to need new ones
#define LONGEST_MOVE 1.2 // of the step, when only the rough curve leads

typedef struct {
  double step, error;
  int known; // 0 when nothing was measured
} point;

typedef struct {
  curve rough;
  double target;       // the error asked for
  double aim;          // a little under it
  double matricesStep; // the step that the matrices of the plan are for
  point under, over;   // the closest trials at both sides of the target
} search;

static point measured(const coder *c, const wve_trial *trial) {
  const double pixels = (double)c->source.dataCount;
  const double sse = trial->sse > 1e-9 ? trial->sse : 1e-9;
  const point p = {log(trial->step), .5 * log(sse / pixels), 1};
  return p;
}

// Gives the plan matrices for another step. It keeps its own when there are
// none.
static int renew_matrices(coder *c, double step) {
  const int classes = c->plan->classesAsked;
  const double noiseFloor = c->plan->noiseFloor;
  int found = 0;
  int e = start_trial(c->current, c->variant, exp(step), classes, noiseFloor,
                      &found);
  if (e == WV_OK && !found)
    e = start_trial(c->current, c->variant, exp(step), 1, noiseFloor, &found);
  if (e != WV_OK || !found)
    return e;
  swap(&c->current, &c->plan);
  return WV_OK;
}

// Codes the plan in full at a step and measures its error. It stays as the best
// one when it is the smallest that meets the target.
static int try_step(coder *c, search *s, double step, point *got) {
  int e = WV_OK;
  if (fabs(step - s->matricesStep) > FAR_STEP) {
    e = renew_matrices(c, step);
    s->matricesStep = step;
  }
  if (e != WV_OK)
    return e;
  wve_trial_copy(c->current, c->plan);
  wve_trial_step(c->current, c->variant, exp(step));
  e = wve_code_trial(c->current, c->variant, &FULL, &c->buffers);
  if (e != WV_OK)
    return e;
  *got = measured(c, c->current);
  if (got->error <= s->target &&
      (c->best->size == 0 || c->current->size < c->best->size))
    swap(&c->current, &c->best);
  return WV_OK;
}

// The step that should give the error of the aim. Between two trials it is on
// the line through them. With one side only it follows the rough curve, moved
// to go through the last measure.
static double next_step(const search *s, const point *last) {
  const point *a = &s->under, *b = &s->over;
  double off, move;
  if (a->known && b->known && b->step > a->step && b->error > a->error)
    return a->step +
           (s->aim - a->error) / (b->error - a->error) * (b->step - a->step);
  off = last->error - interpolate(s->rough.step, s->rough.error, last->step);
  move = interpolate(s->rough.error, s->rough.step, s->aim - off) - last->step;
  return last->step + (move < -LONGEST_MOVE  ? -LONGEST_MOVE
                       : move > LONGEST_MOVE ? LONGEST_MOVE
                                             : move);
}

static int was_tried(const int *tried, int n, double step) {
  const int index = wve_step_index(exp(step));
  for (int i = 0; i < n; ++i)
    if (tried[i] == index)
      return 1;
  return 0;
}

// Tries steps, from the given one on, until the error is just under the target.
// Steps go to the frame as an index with 1024 for every power of two. When the
// next one is an index that was tried, it moves by one and a half to the side
// it needs.
static int close_in(coder *c, search *s, double step) {
  const double tick = 1.5 / 1024 * log(2);
  int tried[MOST_STEPS];
  s->under.known = s->over.known = 0;
  for (int i = 0; i < MOST_STEPS; ++i) {
    point got = {0, 0, 0};
    const int e = try_step(c, s, step, &got);
    if (e != WV_OK)
      return e;
    tried[i] = wve_step_index(exp(got.step));
    if (got.error <= s->target) {
      if (got.error >= s->target - TOLERANCE)
        break;
      if (!s->under.known || got.step > s->under.step)
        s->under = got;
    } else if (!s->over.known || got.step < s->over.step)
      s->over = got;
    step = next_step(s, &got);
    if (was_tried(tried, i + 1, step))
      step += got.error > s->target ? -tick : tick;
    if (was_tried(tried, i + 1, step))
      break;
  }
  return WV_OK;
}

// While every trial came out above the target, goes down from the lowest step
// in moves that grow
static int go_down(coder *c, search *s) {
  for (double move = .0015; c->best->size == 0; move *= 2) {
    const double gap = 1.2 * (s->over.error - s->target);
    int e;
    if (wve_step_index(exp(s->over.step)) == 0)
      return WV_NO_FIT; // no step is that fine
    move = gap > move ? gap : move;
    e = try_step(c, s, s->over.step - move, &s->over);
    if (e != WV_OK)
      return e;
  }
  return WV_OK;
}

// all of it

// The step that the rough curve of a variant gives for the aim
static int first_step(search *s, const wve_variant *variant, double *step) {
  const int e = rough_curve(&s->rough, variant);
  if (e == WV_OK)
    *step = interpolate(s->rough.error, s->rough.step, s->aim);
  return e;
}

// Sets the variants, the trials and their buffers, and the first step
static int prepare(coder *c, search *s, double *step) {
  wve_variant plain;
  int e = wve_variant_plain(&plain, &c->source);
  if (e == WV_OK)
    e = first_step(s, &plain, step);
  wve_variant_free(&plain);
  if (e == WV_OK)
    e = wve_variants_make(c->variants, &c->numVariants, &c->source, exp(*step));
  // what the references leave is smaller, and so is its error
  if (e == WV_OK && c->source.refs > 0)
    e = first_step(s, &c->variants[c->numVariants - 1], step);
  for (int i = 0; i < 3 && e == WV_OK; ++i)
    e = wve_trial_make(&c->trials[i], &c->source);
  if (e == WV_OK)
    e = wve_buffers_make(&c->buffers, c->variants, c->numVariants);
  return e;
}

static int encode(coder *c, double rmse) {
  search s = {.target = log(rmse)};
  point quick;
  double step;
  int e;
  s.aim = s.target - TOLERANCE / 3;
  e = prepare(c, &s, &step);
  if (e == WV_OK)
    e = choose_plan(c, exp(step));
  if (e != WV_OK)
    return e;
  s.matricesStep = step;
  // a full trial has a slightly lower error than a quick one at the same step
  quick = measured(c, c->plan);
  quick.error -= c->source.refs == 0 ? .0065 : .0015;
  step = next_step(&s, &quick);
  e = close_in(c, &s, step);
  if (c->best->size == 0 && c->plan->tile.components < c->source.bands &&
      e != WV_MEMORY) {
    // The plan has fewer components than bands. What they leave out may be more
    // than the target, and no step repairs that. Class matrices keep them all.
    c->plan->classesAsked = 1;
    s.matricesStep = HUGE_VAL;
    e = close_in(c, &s, step);
  }
  return e == WV_OK ? go_down(c, &s) : e;
}

int wv_encode(uint8_t *dst, size_t room, size_t *size, const uint16_t *x,
              int bands, int rows, int cols, double rmse, const wv_ref *ref,
              int refs) {
  coder *c;
  int e;
  c = calloc(1, sizeof(*c));
  if (c == NULL)
    return WV_MEMORY;
  c->plan = &c->trials[0];
  c->current = &c->trials[1];
  c->best = &c->trials[2];
  e = wve_source_make(&c->source, x, bands, rows, cols, ref, refs);
  if (e == WV_OK)
    e = encode(c, rmse);
  if (e == WV_OK && c->best->size > room)
    e = WV_NO_FIT;
  if (e == WV_OK) {
    memcpy(dst, c->best->bytes, c->best->size);
    *size = c->best->size;
  }
  for (int i = 0; i < 3; ++i)
    wve_trial_free(&c->trials[i]);
  for (int i = 0; i < 2; ++i)
    wve_variant_free(&c->variants[i]);
  wve_buffers_free(&c->buffers);
  wve_source_free(&c->source);
  free(c);
  return e;
}
