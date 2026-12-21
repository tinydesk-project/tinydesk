/* nn.c - implementation of the nn.h neural network engine.
 *
 * Layout notes
 * ------------
 *  - Tensors are channel-major (CHW): index(c,y,x) = (c*H + y)*W + x.
 *  - Dense weights are row-major [out][in]; conv weights are [F][C][kh][kw].
 *  - Backprop writes dL/d(input) straight into the previous layer's delta[]
 *    buffer, so no per-layer scratch is needed.
 *  - Hot loops carry optional OpenMP pragmas. They are plain comments unless
 *    the build enables -fopenmp, so single threaded builds are unaffected.
 *    Only loops whose iterations write disjoint memory are parallelised; the
 *    input-gradient passes accumulate into shared buffers and stay serial.
 *  - Gradients are applied through one expression, `g[i] += gscale * grad`:
 *      * mini-batch:  g = layer->dW, gscale = +1   (accumulate)
 *      * online SGD:  g = layer->W,  gscale = -lr  (update in place)
 *    The second form is what keeps a plain MLP at exactly the same memory
 *    footprint as the original MLP-only library.
 */

#include "nn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <float.h>

#ifndef NN_LEAKY_SLOPE
#define NN_LEAKY_SLOPE 0.01f
#endif

/* ===================== RNG ===================== */

static uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

void nn_seed(uint64_t seed)
{
    if (seed == 0)
        seed = (uint64_t)time(NULL) * 0x2545F4914F6CDD1DULL + 1u;
    g_rng_state = seed | 1u;
}

static uint32_t rng_u32(void)
{
    uint64_t x = g_rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng_state = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

/* uniform in [0,1) */
static nn_float rng_unit(void)
{
    return (nn_float)((double)rng_u32() / 4294967296.0);
}

/* uniform in [-limit, limit] */
static nn_float rng_sym(nn_float limit)
{
    return (rng_unit() * 2.0f - 1.0f) * limit;
}

static size_t rng_below(size_t n)
{
    return (size_t)(rng_u32() % (uint32_t)n);
}

/* ===================== Activations ===================== */

static nn_float act_scalar(nn_activation act, nn_float z)
{
    switch (act)
    {
    case NN_ACT_RELU:
        return z > 0.0f ? z : 0.0f;
    case NN_ACT_SIGMOID:
        return 1.0f / (1.0f + expf(-z));
    case NN_ACT_TANH:
        return tanhf(z);
    case NN_ACT_LEAKY_RELU:
        return z > 0.0f ? z : NN_LEAKY_SLOPE * z;
    case NN_ACT_SOFTMAX: /* handled by act_apply() */
    case NN_ACT_NONE:
    default:
        return z;
    }
}

static nn_float act_deriv(nn_activation act, nn_float z, nn_float a)
{
    switch (act)
    {
    case NN_ACT_RELU:
        return z > 0.0f ? 1.0f : 0.0f;
    case NN_ACT_SIGMOID:
        return a * (1.0f - a);
    case NN_ACT_TANH:
        return 1.0f - a * a;
    case NN_ACT_LEAKY_RELU:
        return z > 0.0f ? 1.0f : NN_LEAKY_SLOPE;
    case NN_ACT_SOFTMAX: /* handled by act_backward() */
    case NN_ACT_NONE:
    default:
        return 1.0f;
    }
}

/* z[] -> a[] */
static void act_apply(nn_layer *L)
{
    size_t n = L->out_size;

    if (L->act == NN_ACT_SOFTMAX)
    {
        nn_float max_z = -FLT_MAX;
        for (size_t k = 0; k < n; ++k)
            if (L->z[k] > max_z)
                max_z = L->z[k];

        nn_float sum = 0.0f;
        for (size_t k = 0; k < n; ++k)
        {
            nn_float e = expf(L->z[k] - max_z);
            L->a[k] = e;
            sum += e;
        }
        nn_float inv = 1.0f / (sum > 0.0f ? sum : 1.0f);
        for (size_t k = 0; k < n; ++k)
            L->a[k] *= inv;
        return;
    }

    if (L->act == NN_ACT_NONE)
    {
        memcpy(L->a, L->z, n * sizeof(nn_float));
        return;
    }

    for (size_t k = 0; k < n; ++k)
        L->a[k] = act_scalar(L->act, L->z[k]);
}

/* g[] holds dL/da on entry and dL/dz on exit. */
static void act_backward(nn_layer *L, nn_float *g)
{
    size_t n = L->out_size;

    if (L->act == NN_ACT_NONE)
        return;

    if (L->act == NN_ACT_SOFTMAX)
    {
        nn_float dot = 0.0f;
        for (size_t k = 0; k < n; ++k)
            dot += g[k] * L->a[k];
        for (size_t k = 0; k < n; ++k)
            g[k] = L->a[k] * (g[k] - dot);
        return;
    }

    for (size_t k = 0; k < n; ++k)
    {
        nn_float z = L->z ? L->z[k] : L->a[k];
        g[k] *= act_deriv(L->act, z, L->a[k]);
    }
}

/* ===================== Layer construction ===================== */

static const char *layer_type_name(nn_layer_type t)
{
    switch (t)
    {
    case NN_LAYER_DENSE:     return "dense";
    case NN_LAYER_CONV2D:    return "conv2d";
    case NN_LAYER_MAXPOOL2D: return "maxpool2d";
    case NN_LAYER_AVGPOOL2D: return "avgpool2d";
    case NN_LAYER_FLATTEN:   return "flatten";
    case NN_LAYER_DROPOUT:   return "dropout";
    case NN_LAYER_EMBEDDING: return "embedding";
    default:                 return "?";
    }
}

static void init_weights(nn_layer *L, size_t fan_in, size_t fan_out)
{
    if (!L->W)
        return;

    nn_float limit;
    if (L->type == NN_LAYER_EMBEDDING)
    {
        limit = 0.05f;
    }
    else if (L->act == NN_ACT_RELU || L->act == NN_ACT_LEAKY_RELU)
    {
        /* He uniform */
        limit = sqrtf(6.0f / (nn_float)(fan_in ? fan_in : 1));
    }
    else
    {
        /* Glorot uniform */
        size_t denom = fan_in + fan_out;
        limit = sqrtf(6.0f / (nn_float)(denom ? denom : 1));
    }

    for (size_t i = 0; i < L->n_w; ++i)
        L->W[i] = rng_sym(limit);
    for (size_t i = 0; i < L->n_b; ++i)
        L->b[i] = 0.0f;
}

static nn_layer *push_layer(nn_t *nn)
{
    if (nn->n_layers == nn->cap_layers)
    {
        size_t cap = nn->cap_layers ? nn->cap_layers * 2 : 4;
        nn_layer *tmp = (nn_layer *)realloc(nn->layers, cap * sizeof(nn_layer));
        if (!tmp)
            return NULL;
        nn->layers = tmp;
        nn->cap_layers = cap;
    }
    nn_layer *L = &nn->layers[nn->n_layers];
    memset(L, 0, sizeof(*L));
    return L;
}

/*
 * Single construction path used by every nn_add_*() and by the model loader.
 * `units` means: dense -> neurons, conv -> filters, embedding -> unused.
 */
static int add_layer_raw(nn_t *nn,
                         nn_layer_type type,
                         nn_activation act,
                         size_t units,
                         size_t kh, size_t kw,
                         size_t sh, size_t sw,
                         size_t ph, size_t pw,
                         nn_float drop_p,
                         size_t vocab, size_t embed_dim)
{
    if (!nn)
        return -1;

    nn_shape in = (nn->n_layers == 0) ? nn->input_shape
                                      : nn->layers[nn->n_layers - 1].out_shape;

    nn_layer *L = push_layer(nn);
    if (!L)
        return -1;

    L->type = type;
    L->act = act;
    L->in_shape = in;
    L->in_size = nn_shape_size(in);
    L->kh = kh; L->kw = kw;
    L->stride_h = sh; L->stride_w = sw;
    L->pad_h = ph; L->pad_w = pw;
    L->drop_p = drop_p;
    L->vocab_size = vocab;
    L->embed_dim = embed_dim;

    size_t fan_in = 0, fan_out = 0;
    bool needs_z = false;

    switch (type)
    {
    case NN_LAYER_DENSE:
        if (units == 0)
            goto fail;
        L->out_shape = (nn_shape){units, 1, 1};
        L->n_w = L->in_size * units;
        L->n_b = units;
        fan_in = L->in_size;
        fan_out = units;
        needs_z = true;
        break;

    case NN_LAYER_CONV2D:
    {
        if (units == 0 || kh == 0 || kw == 0 || sh == 0 || sw == 0)
            goto fail;
        if (in.h + 2 * ph < kh || in.w + 2 * pw < kw)
            goto fail;
        size_t oh = (in.h + 2 * ph - kh) / sh + 1;
        size_t ow = (in.w + 2 * pw - kw) / sw + 1;
        L->out_shape = (nn_shape){units, oh, ow};
        L->n_w = units * in.c * kh * kw;
        L->n_b = units;
        fan_in = in.c * kh * kw;
        fan_out = units * kh * kw;
        needs_z = true;
        break;
    }

    case NN_LAYER_MAXPOOL2D:
    case NN_LAYER_AVGPOOL2D:
    {
        if (kh == 0 || kw == 0 || sh == 0 || sw == 0)
            goto fail;
        if (in.h + 2 * ph < kh || in.w + 2 * pw < kw)
            goto fail;
        size_t oh = (in.h + 2 * ph - kh) / sh + 1;
        size_t ow = (in.w + 2 * pw - kw) / sw + 1;
        L->out_shape = (nn_shape){in.c, oh, ow};
        L->act = NN_ACT_NONE;
        break;
    }

    case NN_LAYER_FLATTEN:
        L->out_shape = (nn_shape){L->in_size, 1, 1};
        L->act = NN_ACT_NONE;
        break;

    case NN_LAYER_DROPOUT:
        if (drop_p < 0.0f || drop_p >= 1.0f)
            goto fail;
        L->out_shape = in;
        L->act = NN_ACT_NONE;
        break;

    case NN_LAYER_EMBEDDING:
        if (nn->n_layers != 0)
        {
            fprintf(stderr, "nn: embedding must be the first layer\n");
            goto fail;
        }
        if (vocab == 0 || embed_dim == 0)
            goto fail;
        /* input is a flat sequence of token ids */
        L->out_shape = (nn_shape){embed_dim, 1, L->in_size};
        L->n_w = vocab * embed_dim;
        L->n_b = 0;
        L->act = NN_ACT_NONE;
        break;

    default:
        goto fail;
    }

    L->out_size = nn_shape_size(L->out_shape);
    if (L->out_size == 0)
        goto fail;

    if (L->n_w)
    {
        L->W = (nn_float *)malloc(L->n_w * sizeof(nn_float));
        if (!L->W)
            goto fail;
    }
    if (L->n_b)
    {
        L->b = (nn_float *)calloc(L->n_b, sizeof(nn_float));
        if (!L->b)
            goto fail;
    }
    if (needs_z)
    {
        L->z = (nn_float *)calloc(L->out_size, sizeof(nn_float));
        if (!L->z)
            goto fail;
    }
    L->a = (nn_float *)calloc(L->out_size, sizeof(nn_float));
    L->delta = (nn_float *)calloc(L->out_size, sizeof(nn_float));
    if (!L->a || !L->delta)
        goto fail;

    if (type == NN_LAYER_DROPOUT)
    {
        L->drop_mask = (uint8_t *)calloc(L->out_size, sizeof(uint8_t));
        if (!L->drop_mask)
            goto fail;
    }

    init_weights(L, fan_in, fan_out);

    nn->n_layers++;
    nn->output_size = L->out_size;
    return 0;

fail:
    free(L->W);
    free(L->b);
    free(L->z);
    free(L->a);
    free(L->delta);
    free(L->drop_mask);
    memset(L, 0, sizeof(*L));
    return -1;
}

/* ===================== Public construction ===================== */

nn_t *nn_new(size_t in_c, size_t in_h, size_t in_w)
{
    if (in_c == 0 || in_h == 0 || in_w == 0)
        return NULL;

    nn_t *nn = (nn_t *)calloc(1, sizeof(nn_t));
    if (!nn)
        return NULL;

    nn->input_shape = (nn_shape){in_c, in_h, in_w};
    nn->input_size = in_c * in_h * in_w;
    nn->loss = NN_LOSS_MSE;
    nn->opt = NN_OPT_SGD;

    nn->norm_mean = (nn_float *)calloc(nn->input_size, sizeof(nn_float));
    nn->norm_std = (nn_float *)malloc(nn->input_size * sizeof(nn_float));
    if (!nn->norm_mean || !nn->norm_std)
    {
        free(nn->norm_mean);
        free(nn->norm_std);
        free(nn);
        return NULL;
    }
    for (size_t i = 0; i < nn->input_size; ++i)
        nn->norm_std[i] = 1.0f;

    return nn;
}

/* Target-normalization buffers are only needed by regression users. */
static bool ensure_y_norm(nn_t *nn)
{
    if (!nn || nn->output_size == 0)
        return false;
    if (nn->norm_y_mean && nn->norm_y_std)
        return true;

    free(nn->norm_y_mean);
    free(nn->norm_y_std);
    nn->norm_y_mean = (nn_float *)calloc(nn->output_size, sizeof(nn_float));
    nn->norm_y_std = (nn_float *)malloc(nn->output_size * sizeof(nn_float));
    if (!nn->norm_y_mean || !nn->norm_y_std)
    {
        free(nn->norm_y_mean);
        free(nn->norm_y_std);
        nn->norm_y_mean = NULL;
        nn->norm_y_std = NULL;
        return false;
    }
    for (size_t k = 0; k < nn->output_size; ++k)
        nn->norm_y_std[k] = 1.0f;
    return true;
}

int nn_add_dense(nn_t *nn, size_t units, nn_activation act)
{
    return add_layer_raw(nn, NN_LAYER_DENSE, act, units, 0, 0, 1, 1, 0, 0, 0.0f, 0, 0);
}

int nn_add_conv2d(nn_t *nn, size_t filters,
                  size_t kh, size_t kw,
                  size_t stride_h, size_t stride_w,
                  size_t pad_h, size_t pad_w,
                  nn_activation act)
{
    return add_layer_raw(nn, NN_LAYER_CONV2D, act, filters,
                         kh, kw, stride_h, stride_w, pad_h, pad_w, 0.0f, 0, 0);
}

int nn_add_conv1d(nn_t *nn, size_t filters, size_t k,
                  size_t stride, size_t pad, nn_activation act)
{
    return add_layer_raw(nn, NN_LAYER_CONV2D, act, filters,
                         1, k, 1, stride, 0, pad, 0.0f, 0, 0);
}

int nn_add_maxpool2d(nn_t *nn, size_t kh, size_t kw, size_t stride_h, size_t stride_w)
{
    return add_layer_raw(nn, NN_LAYER_MAXPOOL2D, NN_ACT_NONE, 0,
                         kh, kw, stride_h, stride_w, 0, 0, 0.0f, 0, 0);
}

int nn_add_avgpool2d(nn_t *nn, size_t kh, size_t kw, size_t stride_h, size_t stride_w)
{
    return add_layer_raw(nn, NN_LAYER_AVGPOOL2D, NN_ACT_NONE, 0,
                         kh, kw, stride_h, stride_w, 0, 0, 0.0f, 0, 0);
}

int nn_add_global_maxpool(nn_t *nn)
{
    if (!nn || nn->n_layers == 0)
        return -1;
    nn_shape in = nn->layers[nn->n_layers - 1].out_shape;
    return nn_add_maxpool2d(nn, in.h, in.w, in.h, in.w);
}

int nn_add_global_avgpool(nn_t *nn)
{
    if (!nn || nn->n_layers == 0)
        return -1;
    nn_shape in = nn->layers[nn->n_layers - 1].out_shape;
    return nn_add_avgpool2d(nn, in.h, in.w, in.h, in.w);
}

int nn_add_flatten(nn_t *nn)
{
    return add_layer_raw(nn, NN_LAYER_FLATTEN, NN_ACT_NONE, 0, 0, 0, 1, 1, 0, 0, 0.0f, 0, 0);
}

int nn_add_dropout(nn_t *nn, nn_float p)
{
    return add_layer_raw(nn, NN_LAYER_DROPOUT, NN_ACT_NONE, 0, 0, 0, 1, 1, 0, 0, p, 0, 0);
}

int nn_add_embedding(nn_t *nn, size_t vocab_size, size_t embed_dim)
{
    return add_layer_raw(nn, NN_LAYER_EMBEDDING, NN_ACT_NONE, 0,
                         0, 0, 1, 1, 0, 0, 0.0f, vocab_size, embed_dim);
}

void nn_set_loss(nn_t *nn, nn_loss loss)
{
    if (nn)
        nn->loss = loss;
}

nn_t *nn_create(const size_t *sizes, const nn_activation *acts, size_t n_layers)
{
    if (!sizes || !acts || n_layers == 0)
        return NULL;

    nn_t *nn = nn_new(sizes[0], 1, 1);
    if (!nn)
        return NULL;

    for (size_t l = 0; l < n_layers; ++l)
    {
        if (nn_add_dense(nn, sizes[l + 1], acts[l]) != 0)
        {
            nn_free(nn);
            return NULL;
        }
    }

    /* The legacy API guarantees these exist right after creation. */
    if (!ensure_y_norm(nn))
    {
        nn_free(nn);
        return NULL;
    }
    return nn;
}

void nn_free_training_state(nn_t *nn)
{
    if (!nn)
        return;
    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        free(L->dW); L->dW = NULL;
        free(L->db); L->db = NULL;
        free(L->m_w); L->m_w = NULL;
        free(L->m_b); L->m_b = NULL;
        free(L->v_w); L->v_w = NULL;
        free(L->v_b); L->v_b = NULL;
    }
    nn->has_grads = false;
    nn->has_opt_state = false;
    nn->adam_t = 0;
}

void nn_free(nn_t *nn)
{
    if (!nn)
        return;

    nn_free_training_state(nn);

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        free(L->W);
        free(L->b);
        free(L->z);
        free(L->a);
        free(L->delta);
        free(L->drop_mask);
    }

    free(nn->layers);
    free(nn->norm_mean);
    free(nn->norm_std);
    free(nn->norm_y_mean);
    free(nn->norm_y_std);
    free(nn);
}

/* ===================== Forward ===================== */

static void fwd_dense(nn_layer *L, const nn_float *in)
{
    const long in_size = (long)L->in_size;
    const long out_size = (long)L->out_size;

#ifdef _OPENMP
#pragma omp parallel for if (out_size * in_size > 65536) schedule(static)
#endif
    for (long j = 0; j < out_size; ++j)
    {
        const nn_float *w = &L->W[(size_t)j * (size_t)in_size];
        nn_float z = L->b[j];
        for (long i = 0; i < in_size; ++i)
            z += w[i] * in[i];
        L->z[j] = z;
    }
}

/* Valid kernel-tap range for one output position (avoids per-tap bounds tests). */
static void tap_range(long base, size_t k, size_t extent, size_t *lo, size_t *hi)
{
    long l = -base;
    long h = (long)extent - base;
    if (l < 0) l = 0;
    if (h > (long)k) h = (long)k;
    if (h < l) h = l;
    *lo = (size_t)l;
    *hi = (size_t)h;
}

static void fwd_conv2d(nn_layer *L, const nn_float *in)
{
    const size_t C = L->in_shape.c, H = L->in_shape.h, W = L->in_shape.w;
    const size_t F = L->out_shape.c, OH = L->out_shape.h, OW = L->out_shape.w;
    const size_t kh = L->kh, kw = L->kw;

#ifdef _OPENMP
#pragma omp parallel for if (F * OH * OW * C > 4096) schedule(static)
#endif
    for (long fi = 0; fi < (long)F; ++fi)
    {
        const size_t f = (size_t)fi;
        nn_float *zf = &L->z[f * OH * OW];
        const nn_float *wf = &L->W[f * C * kh * kw];

        for (size_t oh = 0; oh < OH; ++oh)
        {
            long base_h = (long)(oh * L->stride_h) - (long)L->pad_h;
            size_t i0, i1;
            tap_range(base_h, kh, H, &i0, &i1);

            for (size_t ow = 0; ow < OW; ++ow)
            {
                long base_w = (long)(ow * L->stride_w) - (long)L->pad_w;
                size_t j0, j1;
                tap_range(base_w, kw, W, &j0, &j1);

                nn_float acc = L->b[f];
                for (size_t c = 0; c < C; ++c)
                {
                    const nn_float *wc = &wf[c * kh * kw];
                    const nn_float *xc = &in[c * H * W];
                    for (size_t i = i0; i < i1; ++i)
                    {
                        const nn_float *wrow = &wc[i * kw];
                        const nn_float *xrow = &xc[(size_t)(base_h + (long)i) * W];
                        for (size_t j = j0; j < j1; ++j)
                            acc += wrow[j] * xrow[(size_t)(base_w + (long)j)];
                    }
                }
                zf[oh * OW + ow] = acc;
            }
        }
    }
}

static void fwd_pool(nn_layer *L, const nn_float *in, bool is_max)
{
    const size_t C = L->in_shape.c, H = L->in_shape.h, W = L->in_shape.w;
    const size_t OH = L->out_shape.h, OW = L->out_shape.w;
    const size_t kh = L->kh, kw = L->kw;
    const nn_float inv_area = 1.0f / (nn_float)(kh * kw);

    for (size_t c = 0; c < C; ++c)
    {
        const nn_float *xc = &in[c * H * W];
        nn_float *ac = &L->a[c * OH * OW];

        for (size_t oh = 0; oh < OH; ++oh)
        {
            long base_h = (long)(oh * L->stride_h) - (long)L->pad_h;
            size_t i0, i1;
            tap_range(base_h, kh, H, &i0, &i1);

            for (size_t ow = 0; ow < OW; ++ow)
            {
                long base_w = (long)(ow * L->stride_w) - (long)L->pad_w;
                size_t j0, j1;
                tap_range(base_w, kw, W, &j0, &j1);

                nn_float acc = is_max ? -FLT_MAX : 0.0f;
                bool any = false;
                for (size_t i = i0; i < i1; ++i)
                {
                    const nn_float *xrow = &xc[(size_t)(base_h + (long)i) * W];
                    for (size_t j = j0; j < j1; ++j)
                    {
                        nn_float v = xrow[(size_t)(base_w + (long)j)];
                        if (is_max)
                        {
                            if (v > acc)
                                acc = v;
                        }
                        else
                        {
                            acc += v;
                        }
                        any = true;
                    }
                }
                if (!any)
                    acc = 0.0f;
                ac[oh * OW + ow] = is_max ? acc : acc * inv_area;
            }
        }
    }
}

static void fwd_embedding(nn_layer *L, const nn_float *in)
{
    const size_t T = L->in_size;           /* sequence length */
    const size_t D = L->embed_dim;
    const size_t V = L->vocab_size;

    for (size_t t = 0; t < T; ++t)
    {
        long id = (long)(in[t] + 0.5f);
        if (id < 0)
            id = 0;
        if ((size_t)id >= V)
            id = (long)V - 1;

        const nn_float *row = &L->W[(size_t)id * D];
        for (size_t d = 0; d < D; ++d)
            L->a[d * T + t] = row[d];
    }
}

static void fwd_dropout(nn_t *nn, nn_layer *L, const nn_float *in)
{
    size_t n = L->out_size;
    if (!nn->training || L->drop_p <= 0.0f)
    {
        memcpy(L->a, in, n * sizeof(nn_float));
        return;
    }
    nn_float keep = 1.0f - L->drop_p;
    nn_float scale = 1.0f / keep;
    for (size_t i = 0; i < n; ++i)
    {
        uint8_t m = (rng_unit() < keep) ? 1u : 0u;
        L->drop_mask[i] = m;
        L->a[i] = m ? in[i] * scale : 0.0f;
    }
}

void nn_forward(nn_t *nn, const nn_float *x)
{
    if (!nn || !x || nn->n_layers == 0)
        return;

    const nn_float *in = x;

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];

        switch (L->type)
        {
        case NN_LAYER_DENSE:
            fwd_dense(L, in);
            act_apply(L);
            break;
        case NN_LAYER_CONV2D:
            fwd_conv2d(L, in);
            act_apply(L);
            break;
        case NN_LAYER_MAXPOOL2D:
            fwd_pool(L, in, true);
            break;
        case NN_LAYER_AVGPOOL2D:
            fwd_pool(L, in, false);
            break;
        case NN_LAYER_FLATTEN:
            memcpy(L->a, in, L->out_size * sizeof(nn_float));
            break;
        case NN_LAYER_DROPOUT:
            fwd_dropout(nn, L, in);
            break;
        case NN_LAYER_EMBEDDING:
            fwd_embedding(L, in);
            break;
        default:
            break;
        }

        in = L->a;
    }
}

void nn_predict(nn_t *nn, const nn_float *x, nn_float *out)
{
    if (!nn || !out || nn->n_layers == 0)
        return;
    bool was = nn->training;
    nn->training = false;
    nn_forward(nn, x);
    nn->training = was;

    nn_layer *last = &nn->layers[nn->n_layers - 1];
    memcpy(out, last->a, last->out_size * sizeof(nn_float));
}

size_t nn_predict_class(nn_t *nn, const nn_float *x)
{
    if (!nn || nn->n_layers == 0)
        return 0;
    bool was = nn->training;
    nn->training = false;
    nn_forward(nn, x);
    nn->training = was;

    nn_layer *last = &nn->layers[nn->n_layers - 1];
    size_t best = 0;
    for (size_t k = 1; k < last->out_size; ++k)
        if (last->a[k] > last->a[best])
            best = k;
    return best;
}

/* ===================== Loss ===================== */

#define NN_EPS 1e-9f

static nn_float loss_value(const nn_t *nn, const nn_float *y)
{
    const nn_layer *last = &nn->layers[nn->n_layers - 1];
    const nn_float *a = last->a;
    size_t n = last->out_size;
    nn_float s = 0.0f;

    switch (nn->loss)
    {
    case NN_LOSS_CROSS_ENTROPY:
        for (size_t k = 0; k < n; ++k)
            if (y[k] != 0.0f)
                s -= y[k] * logf(a[k] > NN_EPS ? a[k] : NN_EPS);
        break;

    case NN_LOSS_BINARY_CROSS_ENTROPY:
        for (size_t k = 0; k < n; ++k)
        {
            nn_float p = a[k] < NN_EPS ? NN_EPS : (a[k] > 1.0f - NN_EPS ? 1.0f - NN_EPS : a[k]);
            s -= y[k] * logf(p) + (1.0f - y[k]) * logf(1.0f - p);
        }
        break;

    case NN_LOSS_MSE:
    default:
        for (size_t k = 0; k < n; ++k)
        {
            nn_float d = a[k] - y[k];
            s += 0.5f * d * d;
        }
        break;
    }
    return s;
}

/* Writes dL/dz of the output layer into last->delta. */
static void output_delta(nn_t *nn, const nn_float *y)
{
    nn_layer *last = &nn->layers[nn->n_layers - 1];
    const nn_float *a = last->a;
    nn_float *d = last->delta;
    size_t n = last->out_size;

    /* softmax+CE and sigmoid+BCE both collapse to (a - y): exact and stable. */
    if ((nn->loss == NN_LOSS_CROSS_ENTROPY && last->act == NN_ACT_SOFTMAX) ||
        (nn->loss == NN_LOSS_BINARY_CROSS_ENTROPY && last->act == NN_ACT_SIGMOID))
    {
        for (size_t k = 0; k < n; ++k)
            d[k] = a[k] - y[k];
        return;
    }

    switch (nn->loss)
    {
    case NN_LOSS_CROSS_ENTROPY:
        for (size_t k = 0; k < n; ++k)
            d[k] = -y[k] / (a[k] > NN_EPS ? a[k] : NN_EPS);
        break;
    case NN_LOSS_BINARY_CROSS_ENTROPY:
        for (size_t k = 0; k < n; ++k)
        {
            nn_float p = a[k] < NN_EPS ? NN_EPS : (a[k] > 1.0f - NN_EPS ? 1.0f - NN_EPS : a[k]);
            d[k] = (p - y[k]) / (p * (1.0f - p));
        }
        break;
    case NN_LOSS_MSE:
    default:
        for (size_t k = 0; k < n; ++k)
            d[k] = a[k] - y[k];
        break;
    }

    act_backward(last, d);
}

/* ===================== Backward ===================== */

static void bwd_dense(nn_layer *L, const nn_float *in, nn_float *din,
                      nn_float *gW, nn_float *gb, nn_float gscale)
{
    const size_t in_size = L->in_size;
    const size_t out_size = L->out_size;
    const nn_float *delta = L->delta;

    /* Pass 1: dL/d(in) using the *current* weights. */
    if (din)
    {
        for (size_t j = 0; j < out_size; ++j)
        {
            const nn_float *w = &L->W[j * in_size];
            nn_float d = delta[j];
            if (d == 0.0f)
                continue;
            for (size_t i = 0; i < in_size; ++i)
                din[i] += w[i] * d;
        }
    }

    /* Pass 2: parameter gradients. */
    for (size_t j = 0; j < out_size; ++j)
    {
        nn_float d = delta[j];
        gb[j] += gscale * d;
        if (d == 0.0f)
            continue;
        nn_float *g = &gW[j * in_size];
        nn_float gd = gscale * d;
        for (size_t i = 0; i < in_size; ++i)
            g[i] += gd * in[i];
    }
}

static void bwd_conv2d(nn_layer *L, const nn_float *in, nn_float *din,
                       nn_float *gW, nn_float *gb, nn_float gscale)
{
    const size_t C = L->in_shape.c, H = L->in_shape.h, W = L->in_shape.w;
    const size_t F = L->out_shape.c, OH = L->out_shape.h, OW = L->out_shape.w;
    const size_t kh = L->kh, kw = L->kw;

    /* Pass 1: dL/d(in). Must finish before the weights move (online SGD
     * aliases gW onto W). */
    if (din)
    {
        for (size_t f = 0; f < F; ++f)
        {
            const nn_float *df = &L->delta[f * OH * OW];
            const nn_float *wf = &L->W[f * C * kh * kw];

            for (size_t oh = 0; oh < OH; ++oh)
            {
                long base_h = (long)(oh * L->stride_h) - (long)L->pad_h;
                size_t i0, i1;
                tap_range(base_h, kh, H, &i0, &i1);

                for (size_t ow = 0; ow < OW; ++ow)
                {
                    nn_float d = df[oh * OW + ow];
                    if (d == 0.0f)
                        continue;
                    long base_w = (long)(ow * L->stride_w) - (long)L->pad_w;
                    size_t j0, j1;
                    tap_range(base_w, kw, W, &j0, &j1);

                    for (size_t c = 0; c < C; ++c)
                    {
                        const nn_float *wc = &wf[c * kh * kw];
                        nn_float *dc = &din[c * H * W];
                        for (size_t i = i0; i < i1; ++i)
                        {
                            const nn_float *wrow = &wc[i * kw];
                            nn_float *drow = &dc[(size_t)(base_h + (long)i) * W];
                            for (size_t j = j0; j < j1; ++j)
                                drow[(size_t)(base_w + (long)j)] += wrow[j] * d;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2: dL/dW and dL/db. Each filter owns a disjoint slice of gW. */
#ifdef _OPENMP
#pragma omp parallel for if (F * OH * OW * C > 4096) schedule(static)
#endif
    for (long fi = 0; fi < (long)F; ++fi)
    {
        const size_t f = (size_t)fi;
        const nn_float *df = &L->delta[f * OH * OW];
        nn_float *gf = &gW[f * C * kh * kw];
        nn_float bsum = 0.0f;

        for (size_t oh = 0; oh < OH; ++oh)
        {
            long base_h = (long)(oh * L->stride_h) - (long)L->pad_h;
            size_t i0, i1;
            tap_range(base_h, kh, H, &i0, &i1);

            for (size_t ow = 0; ow < OW; ++ow)
            {
                nn_float d = df[oh * OW + ow];
                bsum += d;
                if (d == 0.0f)
                    continue;
                long base_w = (long)(ow * L->stride_w) - (long)L->pad_w;
                size_t j0, j1;
                tap_range(base_w, kw, W, &j0, &j1);
                nn_float gd = gscale * d;

                for (size_t c = 0; c < C; ++c)
                {
                    nn_float *gc = &gf[c * kh * kw];
                    const nn_float *xc = &in[c * H * W];
                    for (size_t i = i0; i < i1; ++i)
                    {
                        nn_float *grow = &gc[i * kw];
                        const nn_float *xrow = &xc[(size_t)(base_h + (long)i) * W];
                        for (size_t j = j0; j < j1; ++j)
                            grow[j] += gd * xrow[(size_t)(base_w + (long)j)];
                    }
                }
            }
        }
        gb[f] += gscale * bsum;
    }
}

static void bwd_pool(nn_layer *L, const nn_float *in, nn_float *din, bool is_max)
{
    if (!din)
        return;

    const size_t C = L->in_shape.c, H = L->in_shape.h, W = L->in_shape.w;
    const size_t OH = L->out_shape.h, OW = L->out_shape.w;
    const size_t kh = L->kh, kw = L->kw;
    const nn_float inv_area = 1.0f / (nn_float)(kh * kw);

    for (size_t c = 0; c < C; ++c)
    {
        const nn_float *xc = &in[c * H * W];
        nn_float *dc = &din[c * H * W];
        const nn_float *gc = &L->delta[c * OH * OW];

        for (size_t oh = 0; oh < OH; ++oh)
        {
            long base_h = (long)(oh * L->stride_h) - (long)L->pad_h;
            size_t i0, i1;
            tap_range(base_h, kh, H, &i0, &i1);

            for (size_t ow = 0; ow < OW; ++ow)
            {
                nn_float g = gc[oh * OW + ow];
                long base_w = (long)(ow * L->stride_w) - (long)L->pad_w;
                size_t j0, j1;
                tap_range(base_w, kw, W, &j0, &j1);

                if (is_max)
                {
                    /* Recompute the argmax instead of caching it: same answer,
                     * zero extra memory. Ties resolve to the first maximum,
                     * exactly as in fwd_pool(). */
                    nn_float best = -FLT_MAX;
                    size_t bi = 0, bj = 0;
                    bool any = false;
                    for (size_t i = i0; i < i1; ++i)
                    {
                        const nn_float *xrow = &xc[(size_t)(base_h + (long)i) * W];
                        for (size_t j = j0; j < j1; ++j)
                        {
                            nn_float v = xrow[(size_t)(base_w + (long)j)];
                            if (!any || v > best)
                            {
                                best = v;
                                bi = i;
                                bj = j;
                                any = true;
                            }
                        }
                    }
                    if (any)
                        dc[(size_t)(base_h + (long)bi) * W + (size_t)(base_w + (long)bj)] += g;
                }
                else
                {
                    nn_float gs = g * inv_area;
                    for (size_t i = i0; i < i1; ++i)
                    {
                        nn_float *drow = &dc[(size_t)(base_h + (long)i) * W];
                        for (size_t j = j0; j < j1; ++j)
                            drow[(size_t)(base_w + (long)j)] += gs;
                    }
                }
            }
        }
    }
}

static void bwd_embedding(nn_layer *L, const nn_float *in,
                          nn_float *gW, nn_float gscale)
{
    const size_t T = L->in_size;
    const size_t D = L->embed_dim;
    const size_t V = L->vocab_size;

    for (size_t t = 0; t < T; ++t)
    {
        long id = (long)(in[t] + 0.5f);
        if (id < 0)
            id = 0;
        if ((size_t)id >= V)
            id = (long)V - 1;

        nn_float *grow = &gW[(size_t)id * D];
        for (size_t d = 0; d < D; ++d)
            grow[d] += gscale * L->delta[d * T + t];
    }
}

static void bwd_dropout(nn_t *nn, nn_layer *L, nn_float *din)
{
    if (!din)
        return;
    size_t n = L->out_size;
    if (!nn->training || L->drop_p <= 0.0f)
    {
        for (size_t i = 0; i < n; ++i)
            din[i] += L->delta[i];
        return;
    }
    nn_float scale = 1.0f / (1.0f - L->drop_p);
    for (size_t i = 0; i < n; ++i)
        if (L->drop_mask[i])
            din[i] += L->delta[i] * scale;
}

/*
 * Full backward sweep.
 *   accumulate == true  -> gradients go to dW/db (mini-batch training)
 *   accumulate == false -> weights are updated in place with gscale = -lr
 */
static void nn_backward(nn_t *nn, const nn_float *x, const nn_float *y,
                        bool accumulate, nn_float lr)
{
    const nn_float gscale = accumulate ? 1.0f : -lr;

    output_delta(nn, y);

    for (size_t li = nn->n_layers; li-- > 0;)
    {
        nn_layer *L = &nn->layers[li];
        const nn_float *in = (li == 0) ? x : nn->layers[li - 1].a;
        nn_float *din = (li == 0) ? NULL : nn->layers[li - 1].delta;

        if (din)
            memset(din, 0, nn->layers[li - 1].out_size * sizeof(nn_float));

        nn_float *gW = accumulate ? L->dW : L->W;
        nn_float *gb = accumulate ? L->db : L->b;

        switch (L->type)
        {
        case NN_LAYER_DENSE:
            bwd_dense(L, in, din, gW, gb, gscale);
            break;
        case NN_LAYER_CONV2D:
            bwd_conv2d(L, in, din, gW, gb, gscale);
            break;
        case NN_LAYER_MAXPOOL2D:
            bwd_pool(L, in, din, true);
            break;
        case NN_LAYER_AVGPOOL2D:
            bwd_pool(L, in, din, false);
            break;
        case NN_LAYER_FLATTEN:
            if (din)
                for (size_t i = 0; i < L->out_size; ++i)
                    din[i] += L->delta[i];
            break;
        case NN_LAYER_DROPOUT:
            bwd_dropout(nn, L, din);
            break;
        case NN_LAYER_EMBEDDING:
            bwd_embedding(L, in, gW, gscale);
            break;
        default:
            break;
        }

        /* din currently holds dL/da of the previous layer; fold in its
         * activation derivative so it becomes that layer's delta (dL/dz). */
        if (din)
            act_backward(&nn->layers[li - 1], din);
    }
}

void nn_train_sample(nn_t *nn, const nn_float *x, const nn_float *y, nn_float learning_rate)
{
    if (!nn || !x || !y || nn->n_layers == 0)
        return;
    bool was = nn->training;
    nn->training = true;
    nn_forward(nn, x);
    nn_backward(nn, x, y, false, learning_rate);
    nn->training = was;
}

/* ===================== Optimizer ===================== */

static bool alloc_grads(nn_t *nn);
static void zero_grads(nn_t *nn);

int nn_compute_gradients(nn_t *nn, const nn_float *x, const nn_float *y, bool zero_first)
{
    if (!nn || !x || !y || nn->n_layers == 0)
        return -1;
    if (!alloc_grads(nn))
        return -2;
    if (zero_first)
        zero_grads(nn);

    nn_forward(nn, x);
    nn_backward(nn, x, y, true, 0.0f);
    return 0;
}

static bool alloc_grads(nn_t *nn)
{
    if (nn->has_grads)
        return true;
    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        if (L->n_w)
        {
            L->dW = (nn_float *)calloc(L->n_w, sizeof(nn_float));
            if (!L->dW)
                return false;
        }
        if (L->n_b)
        {
            L->db = (nn_float *)calloc(L->n_b, sizeof(nn_float));
            if (!L->db)
                return false;
        }
    }
    nn->has_grads = true;
    return true;
}

static bool alloc_opt_state(nn_t *nn, nn_optimizer opt)
{
    if (opt == NN_OPT_SGD || nn->has_opt_state)
        return true;
    bool adam = (opt == NN_OPT_ADAM);

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        if (L->n_w)
        {
            L->m_w = (nn_float *)calloc(L->n_w, sizeof(nn_float));
            if (!L->m_w) return false;
            if (adam)
            {
                L->v_w = (nn_float *)calloc(L->n_w, sizeof(nn_float));
                if (!L->v_w) return false;
            }
        }
        if (L->n_b)
        {
            L->m_b = (nn_float *)calloc(L->n_b, sizeof(nn_float));
            if (!L->m_b) return false;
            if (adam)
            {
                L->v_b = (nn_float *)calloc(L->n_b, sizeof(nn_float));
                if (!L->v_b) return false;
            }
        }
    }
    nn->has_opt_state = true;
    return true;
}

static void zero_grads(nn_t *nn)
{
    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        if (L->dW) memset(L->dW, 0, L->n_w * sizeof(nn_float));
        if (L->db) memset(L->db, 0, L->n_b * sizeof(nn_float));
    }
}

static void apply_grads(nn_t *nn, const nn_train_cfg *cfg, nn_float inv_batch, nn_float lr)
{
    nn_float clip_scale = 1.0f;

    if (cfg->grad_clip > 0.0f)
    {
        nn_float sq = 0.0f;
        for (size_t l = 0; l < nn->n_layers; ++l)
        {
            nn_layer *L = &nn->layers[l];
            for (size_t i = 0; i < L->n_w; ++i) sq += L->dW[i] * L->dW[i];
            for (size_t i = 0; i < L->n_b; ++i) sq += L->db[i] * L->db[i];
        }
        nn_float norm = sqrtf(sq) * inv_batch;
        if (norm > cfg->grad_clip)
            clip_scale = cfg->grad_clip / norm;
    }

    nn_float b1c = 1.0f, b2c = 1.0f;
    if (cfg->opt == NN_OPT_ADAM)
    {
        nn->adam_t++;
        b1c = 1.0f - powf(cfg->beta1, (nn_float)nn->adam_t);
        b2c = 1.0f - powf(cfg->beta2, (nn_float)nn->adam_t);
        if (b1c <= 0.0f) b1c = NN_EPS;
        if (b2c <= 0.0f) b2c = NN_EPS;
    }

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];

        for (int which = 0; which < 2; ++which)
        {
            nn_float *p  = which ? L->b  : L->W;
            nn_float *gp = which ? L->db : L->dW;
            nn_float *m  = which ? L->m_b : L->m_w;
            nn_float *v  = which ? L->v_b : L->v_w;
            size_t n     = which ? L->n_b : L->n_w;
            /* Weight decay applies to weights only, never to biases. */
            nn_float l2  = which ? 0.0f : cfg->l2;

            if (!p || !gp)
                continue;

            for (size_t i = 0; i < n; ++i)
            {
                nn_float g = gp[i] * inv_batch * clip_scale + l2 * p[i];

                switch (cfg->opt)
                {
                case NN_OPT_MOMENTUM:
                    m[i] = cfg->momentum * m[i] - lr * g;
                    p[i] += m[i];
                    break;
                case NN_OPT_ADAM:
                {
                    m[i] = cfg->beta1 * m[i] + (1.0f - cfg->beta1) * g;
                    v[i] = cfg->beta2 * v[i] + (1.0f - cfg->beta2) * g * g;
                    nn_float mh = m[i] / b1c;
                    nn_float vh = v[i] / b2c;
                    p[i] -= lr * mh / (sqrtf(vh) + cfg->eps);
                    break;
                }
                case NN_OPT_SGD:
                default:
                    p[i] -= lr * g;
                    break;
                }
            }
        }
    }
}

/* ===================== Training loop ===================== */

nn_train_cfg nn_train_cfg_default(void)
{
    nn_train_cfg c;
    memset(&c, 0, sizeof(c));
    c.epochs = 10;
    c.batch_size = 32;
    c.lr = 0.001f;
    c.lr_decay = 1.0f;
    c.l2 = 0.0f;
    c.grad_clip = 0.0f;
    c.opt = NN_OPT_ADAM;
    c.momentum = 0.9f;
    c.beta1 = 0.9f;
    c.beta2 = 0.999f;
    c.eps = 1e-8f;
    c.shuffle = true;
    c.verbose = 1;
    return c;
}

nn_float nn_evaluate(nn_t *nn, const nn_float *x, const nn_float *y, size_t n_samples)
{
    if (!nn || !x || !y || n_samples == 0 || nn->n_layers == 0)
        return 0.0f;

    bool was = nn->training;
    nn->training = false;

    nn_float total = 0.0f;
    for (size_t s = 0; s < n_samples; ++s)
    {
        nn_forward(nn, &x[s * nn->input_size]);
        total += loss_value(nn, &y[s * nn->output_size]);
    }

    nn->training = was;
    return total / (nn_float)n_samples;
}

nn_float nn_accuracy(nn_t *nn, const nn_float *x, const nn_float *y, size_t n_samples)
{
    if (!nn || !x || !y || n_samples == 0 || nn->n_layers == 0)
        return 0.0f;

    size_t correct = 0;
    for (size_t s = 0; s < n_samples; ++s)
    {
        size_t pred = nn_predict_class(nn, &x[s * nn->input_size]);
        const nn_float *yt = &y[s * nn->output_size];
        size_t truth = 0;
        for (size_t k = 1; k < nn->output_size; ++k)
            if (yt[k] > yt[truth])
                truth = k;
        if (pred == truth)
            correct++;
    }
    return (nn_float)correct / (nn_float)n_samples;
}

nn_float nn_fit(nn_t *nn,
                const nn_float *x,
                const nn_float *y,
                size_t n_samples,
                const nn_train_cfg *cfg_in)
{
    if (!nn || !x || !y || n_samples == 0 || nn->n_layers == 0)
        return 0.0f;

    nn_train_cfg cfg = cfg_in ? *cfg_in : nn_train_cfg_default();
    if (cfg.batch_size == 0)
        cfg.batch_size = 1;
    if (cfg.batch_size > n_samples)
        cfg.batch_size = n_samples;

    /* The in-place path allocates no gradient buffers at all. */
    bool direct = (cfg.batch_size == 1 && cfg.opt == NN_OPT_SGD &&
                   cfg.l2 == 0.0f && cfg.grad_clip == 0.0f);

    if (!direct)
    {
        /* Moments from a different optimizer are meaningless; start over. */
        if (nn->has_opt_state && nn->opt != cfg.opt)
            nn_free_training_state(nn);

        if (!alloc_grads(nn) || !alloc_opt_state(nn, cfg.opt))
        {
            fprintf(stderr, "nn_fit: out of memory allocating training state\n");
            return 0.0f;
        }
        nn->opt = cfg.opt;
    }

    size_t *idx = (size_t *)malloc(n_samples * sizeof(size_t));
    if (!idx)
        return 0.0f;

    /* Scratch for the augmented copy; only needed when a transform is set. */
    nn_float *aug_buf = NULL;
    if (cfg.augment)
    {
        aug_buf = (nn_float *)malloc(nn->input_size * sizeof(nn_float));
        if (!aug_buf)
        {
            free(idx);
            return 0.0f;
        }
    }
    for (size_t i = 0; i < n_samples; ++i)
        idx[i] = i;

    const size_t in_size = nn->input_size;
    const size_t out_size = nn->output_size;
    nn_float lr = cfg.lr;
    nn_float last_loss = 0.0f;

    for (size_t epoch = 0; epoch < cfg.epochs; ++epoch)
    {
        if (cfg.shuffle)
        {
            for (size_t i = n_samples; i-- > 1;)
            {
                size_t j = rng_below(i + 1);
                size_t t = idx[i]; idx[i] = idx[j]; idx[j] = t;
            }
        }

        clock_t t0 = clock();
        nn_float epoch_loss = 0.0f;
        nn->training = true;

        /* Progress lines are newline terminated so redirected logs stay readable. */
        size_t n_batches = (n_samples + cfg.batch_size - 1) / cfg.batch_size;
        size_t report_every = n_batches / 5;
        if (report_every == 0)
            report_every = 1;

        for (size_t start = 0; start < n_samples; start += cfg.batch_size)
        {
            size_t end = start + cfg.batch_size;
            if (end > n_samples)
                end = n_samples;
            size_t bn = end - start;

            if (!direct)
                zero_grads(nn);

            for (size_t s = start; s < end; ++s)
            {
                const nn_float *xs = &x[idx[s] * in_size];
                const nn_float *ys = &y[idx[s] * out_size];

                if (cfg.augment)
                {
                    cfg.augment(aug_buf, xs, in_size, cfg.augment_user);
                    xs = aug_buf;
                }

                nn_forward(nn, xs);
                epoch_loss += loss_value(nn, ys);
                nn_backward(nn, xs, ys, !direct, lr);
            }

            if (!direct)
                apply_grads(nn, &cfg, 1.0f / (nn_float)bn, lr);

            size_t batch_no = start / cfg.batch_size;
            if (cfg.verbose >= 2 && batch_no > 0 && batch_no % report_every == 0)
            {
                printf("  epoch %3zu/%zu  %6zu/%zu samples\n",
                       epoch + 1, cfg.epochs, end, n_samples);
                fflush(stdout);
            }
        }

        nn->training = false;
        epoch_loss /= (nn_float)n_samples;
        last_loss = epoch_loss;

        nn_float val_loss = -1.0f, val_acc = -1.0f;
        if (cfg.val_x && cfg.val_y && cfg.val_n)
        {
            val_loss = nn_evaluate(nn, cfg.val_x, cfg.val_y, cfg.val_n);
            val_acc = nn_accuracy(nn, cfg.val_x, cfg.val_y, cfg.val_n);
        }

        if (cfg.verbose >= 1)
        {
            double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
            printf("epoch %3zu/%zu  loss %.6f", epoch + 1, cfg.epochs, (double)epoch_loss);
            if (val_loss >= 0.0f)
                printf("  val_loss %.6f  val_acc %.4f", (double)val_loss, (double)val_acc);
            printf("  lr %.5g  %.2fs\n", (double)lr, secs);
            fflush(stdout);
        }

        if (cfg.on_epoch)
            cfg.on_epoch(epoch, epoch_loss, val_loss, val_acc, cfg.user);

        lr *= cfg.lr_decay;
    }

    free(idx);
    free(aug_buf);
    return last_loss;
}

void nn_train(nn_t *nn,
              const nn_float *x,
              const nn_float *y,
              size_t n_samples,
              size_t n_epochs,
              nn_float learning_rate)
{
    if (!nn || !x || !y)
        return;

    size_t in_size = nn->input_size;
    size_t out_size = nn->output_size;

    for (size_t epoch = 0; epoch < n_epochs; ++epoch)
    {
        nn_float epoch_loss = 0.0f;

        for (size_t s = 0; s < n_samples; ++s)
        {
            const nn_float *x_s = &x[s * in_size];
            const nn_float *y_s = &y[s * out_size];

            nn_train_sample(nn, x_s, y_s, learning_rate);

            nn_forward(nn, x_s);
            epoch_loss += loss_value(nn, y_s);
        }

        epoch_loss /= (nn_float)n_samples;
        printf("Epoch %zu, mean loss = %f\n", epoch, (double)epoch_loss);
    }
}

/* ===================== Introspection ===================== */

size_t nn_num_params(const nn_t *nn)
{
    if (!nn)
        return 0;
    size_t n = 0;
    for (size_t l = 0; l < nn->n_layers; ++l)
        n += nn->layers[l].n_w + nn->layers[l].n_b;
    return n;
}

size_t nn_memory_bytes(const nn_t *nn)
{
    if (!nn)
        return 0;

    size_t bytes = sizeof(nn_t) + nn->cap_layers * sizeof(nn_layer);
    bytes += 2 * nn->input_size * sizeof(nn_float);
    if (nn->norm_y_mean) bytes += nn->output_size * sizeof(nn_float);
    if (nn->norm_y_std)  bytes += nn->output_size * sizeof(nn_float);

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        const nn_layer *L = &nn->layers[l];
        bytes += (L->n_w + L->n_b) * sizeof(nn_float);          /* W, b */
        if (L->z) bytes += L->out_size * sizeof(nn_float);
        bytes += 2 * L->out_size * sizeof(nn_float);            /* a, delta */
        if (L->drop_mask) bytes += L->out_size * sizeof(uint8_t);
        if (L->dW) bytes += L->n_w * sizeof(nn_float);
        if (L->db) bytes += L->n_b * sizeof(nn_float);
        if (L->m_w) bytes += L->n_w * sizeof(nn_float);
        if (L->m_b) bytes += L->n_b * sizeof(nn_float);
        if (L->v_w) bytes += L->n_w * sizeof(nn_float);
        if (L->v_b) bytes += L->n_b * sizeof(nn_float);
    }
    return bytes;
}

static const char *act_name(nn_activation a)
{
    switch (a)
    {
    case NN_ACT_RELU:       return "relu";
    case NN_ACT_SIGMOID:    return "sigmoid";
    case NN_ACT_TANH:       return "tanh";
    case NN_ACT_LEAKY_RELU: return "lrelu";
    case NN_ACT_SOFTMAX:    return "softmax";
    case NN_ACT_NONE:
    default:                return "-";
    }
}

void nn_summary(const nn_t *nn)
{
    if (!nn)
        return;

    printf("---------------------------------------------------------------------\n");
    printf("%-3s %-10s %-8s %-16s %-16s %10s\n",
           "#", "layer", "act", "input", "output", "params");
    printf("---------------------------------------------------------------------\n");

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        const nn_layer *L = &nn->layers[l];
        char in_s[32], out_s[32];
        /* %zu is unsupported by some C runtimes inside snprintf. */
        snprintf(in_s, sizeof(in_s), "%lux%lux%lu",
                 (unsigned long)L->in_shape.c, (unsigned long)L->in_shape.h,
                 (unsigned long)L->in_shape.w);
        snprintf(out_s, sizeof(out_s), "%lux%lux%lu",
                 (unsigned long)L->out_shape.c, (unsigned long)L->out_shape.h,
                 (unsigned long)L->out_shape.w);
        printf("%-3zu %-10s %-8s %-16s %-16s %10zu\n",
               l, layer_type_name(L->type), act_name(L->act), in_s, out_s, L->n_w + L->n_b);
    }

    printf("---------------------------------------------------------------------\n");
    printf("params: %zu   memory: %.2f MB\n",
           nn_num_params(nn), (double)nn_memory_bytes(nn) / (1024.0 * 1024.0));
    printf("---------------------------------------------------------------------\n");
}

/* ===================== Input normalization ===================== */

void nn_normalize_fit(nn_t *nn, const nn_float *x, size_t n_samples)
{
    if (!nn || !x || n_samples == 0)
    {
        fprintf(stderr, "nn_normalize_fit: invalid args\n");
        return;
    }

    size_t d = nn->input_size;
    if (!nn->norm_mean || !nn->norm_std)
    {
        fprintf(stderr, "nn_normalize_fit: norm buffers missing (input_size=%zu)\n", d);
        return;
    }

    for (size_t i = 0; i < d; ++i)
    {
        nn->norm_mean[i] = 0.0f;
        nn->norm_std[i] = 0.0f;
    }

    for (size_t s = 0; s < n_samples; ++s)
    {
        const nn_float *row = &x[s * d];
        for (size_t i = 0; i < d; ++i)
            nn->norm_mean[i] += row[i];
    }
    for (size_t i = 0; i < d; ++i)
        nn->norm_mean[i] /= (nn_float)n_samples;

    for (size_t s = 0; s < n_samples; ++s)
    {
        const nn_float *row = &x[s * d];
        for (size_t i = 0; i < d; ++i)
        {
            nn_float diff = row[i] - nn->norm_mean[i];
            nn->norm_std[i] += diff * diff;
        }
    }
    for (size_t i = 0; i < d; ++i)
    {
        nn->norm_std[i] = sqrtf(nn->norm_std[i] / (nn_float)n_samples);
        if (nn->norm_std[i] < 1e-8f)
            nn->norm_std[i] = 1.0f;
    }
}

void nn_normalize_apply(nn_t *nn, nn_float *x_norm, const nn_float *x)
{
    if (!nn || !x_norm || !x)
        return;
    for (size_t i = 0; i < nn->input_size; ++i)
        x_norm[i] = (x[i] - nn->norm_mean[i]) / nn->norm_std[i];
}

void nn_normalize_dataset(nn_t *nn, nn_float *x, size_t n_samples)
{
    if (!nn || !x)
        return;
    size_t d = nn->input_size;
    for (size_t s = 0; s < n_samples; ++s)
    {
        nn_float *row = &x[s * d];
        for (size_t i = 0; i < d; ++i)
            row[i] = (row[i] - nn->norm_mean[i]) / nn->norm_std[i];
    }
}

/* ===================== Target normalization ===================== */

void nn_target_normalize_fit(nn_t *nn, const nn_float *y, size_t n_samples)
{
    if (!nn || !y || n_samples == 0 || !ensure_y_norm(nn))
        return;

    size_t d = nn->output_size;
    for (size_t k = 0; k < d; ++k)
    {
        nn->norm_y_mean[k] = 0.0f;
        nn->norm_y_std[k] = 0.0f;
    }

    for (size_t s = 0; s < n_samples; ++s)
    {
        const nn_float *row = &y[s * d];
        for (size_t k = 0; k < d; ++k)
            nn->norm_y_mean[k] += row[k];
    }
    for (size_t k = 0; k < d; ++k)
        nn->norm_y_mean[k] /= (nn_float)n_samples;

    for (size_t s = 0; s < n_samples; ++s)
    {
        const nn_float *row = &y[s * d];
        for (size_t k = 0; k < d; ++k)
        {
            nn_float diff = row[k] - nn->norm_y_mean[k];
            nn->norm_y_std[k] += diff * diff;
        }
    }
    for (size_t k = 0; k < d; ++k)
    {
        nn->norm_y_std[k] = sqrtf(nn->norm_y_std[k] / (nn_float)n_samples);
        if (nn->norm_y_std[k] < 1e-8f)
            nn->norm_y_std[k] = 1.0f;
    }
}

void nn_target_normalize_dataset(nn_t *nn, nn_float *y, size_t n_samples)
{
    if (!nn || !y || !nn->norm_y_mean)
        return;
    size_t d = nn->output_size;
    for (size_t s = 0; s < n_samples; ++s)
    {
        nn_float *row = &y[s * d];
        for (size_t k = 0; k < d; ++k)
            row[k] = (row[k] - nn->norm_y_mean[k]) / nn->norm_y_std[k];
    }
}

void nn_target_denormalize(nn_t *nn, nn_float *y_denorm, const nn_float *y_norm)
{
    if (!nn || !y_denorm || !y_norm)
        return;
    if (!nn->norm_y_mean || !nn->norm_y_std)
    {
        memcpy(y_denorm, y_norm, nn->output_size * sizeof(nn_float));
        return;
    }
    for (size_t k = 0; k < nn->output_size; ++k)
        y_denorm[k] = y_norm[k] * nn->norm_y_std[k] + nn->norm_y_mean[k];
}

/* ===================== Save / load ===================== */

#define NN_MAGIC_V3 "BNN3"
#define NN_MAGIC_V2 "BNN2"
#define NN_VERSION_V3 3u
#define NN_VERSION_V2 1u

/* On-disk layer descriptor (all fields fixed width). */
typedef struct {
    uint32_t type;
    uint32_t act;
    uint32_t in_c, in_h, in_w;
    uint32_t out_c, out_h, out_w;
    uint32_t kh, kw, sh, sw, ph, pw;
    uint32_t vocab, embed_dim;
    uint32_t n_w, n_b;
    float drop_p;
} nn_layer_rec;

int nn_save_model(const nn_t *nn, const char *path)
{
    if (!nn || !path || nn->n_layers == 0)
        return -1;

    /* ensure_y_norm needs a non-const handle; the arrays are bookkeeping only. */
    if (!ensure_y_norm((nn_t *)nn))
        return -2;

    FILE *fp = fopen(path, "wb");
    if (!fp)
    {
        perror("nn_save_model fopen");
        return -2;
    }

    struct {
        char magic[4];
        uint32_t version;
        uint32_t n_layers;
        uint32_t in_c, in_h, in_w;
        uint32_t output_size;
        uint32_t loss;
    } hdr;

    memcpy(hdr.magic, NN_MAGIC_V3, 4);
    hdr.version = NN_VERSION_V3;
    hdr.n_layers = (uint32_t)nn->n_layers;
    hdr.in_c = (uint32_t)nn->input_shape.c;
    hdr.in_h = (uint32_t)nn->input_shape.h;
    hdr.in_w = (uint32_t)nn->input_shape.w;
    hdr.output_size = (uint32_t)nn->output_size;
    hdr.loss = (uint32_t)nn->loss;

    if (fwrite(&hdr, sizeof(hdr), 1, fp) != 1)
        goto io_error;

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        const nn_layer *L = &nn->layers[l];
        nn_layer_rec r;
        memset(&r, 0, sizeof(r));
        r.type = (uint32_t)L->type;
        r.act = (uint32_t)L->act;
        r.in_c = (uint32_t)L->in_shape.c;
        r.in_h = (uint32_t)L->in_shape.h;
        r.in_w = (uint32_t)L->in_shape.w;
        r.out_c = (uint32_t)L->out_shape.c;
        r.out_h = (uint32_t)L->out_shape.h;
        r.out_w = (uint32_t)L->out_shape.w;
        r.kh = (uint32_t)L->kh; r.kw = (uint32_t)L->kw;
        r.sh = (uint32_t)L->stride_h; r.sw = (uint32_t)L->stride_w;
        r.ph = (uint32_t)L->pad_h; r.pw = (uint32_t)L->pad_w;
        r.vocab = (uint32_t)L->vocab_size;
        r.embed_dim = (uint32_t)L->embed_dim;
        r.n_w = (uint32_t)L->n_w;
        r.n_b = (uint32_t)L->n_b;
        r.drop_p = L->drop_p;

        if (fwrite(&r, sizeof(r), 1, fp) != 1)
            goto io_error;
    }

    if (fwrite(nn->norm_mean, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fwrite(nn->norm_std, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fwrite(nn->norm_y_mean, sizeof(nn_float), nn->output_size, fp) != nn->output_size ||
        fwrite(nn->norm_y_std, sizeof(nn_float), nn->output_size, fp) != nn->output_size)
        goto io_error;

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        const nn_layer *L = &nn->layers[l];
        if (L->n_w && fwrite(L->W, sizeof(nn_float), L->n_w, fp) != L->n_w)
            goto io_error;
        if (L->n_b && fwrite(L->b, sizeof(nn_float), L->n_b, fp) != L->n_b)
            goto io_error;
    }

    fclose(fp);
    return 0;

io_error:
    fclose(fp);
    return -3;
}

/* Legacy dense-only format written by the MLP-era library. */
static nn_t *load_v2(FILE *fp, uint32_t n_layers, uint32_t input_size, uint32_t output_size)
{
    uint32_t *sizes_u32 = (uint32_t *)malloc((n_layers + 1) * sizeof(uint32_t));
    uint32_t *acts_u32 = (uint32_t *)malloc(n_layers * sizeof(uint32_t));
    size_t *sizes = (size_t *)malloc((n_layers + 1) * sizeof(size_t));
    nn_activation *acts = (nn_activation *)malloc(n_layers * sizeof(nn_activation));
    nn_t *nn = NULL;

    if (!sizes_u32 || !acts_u32 || !sizes || !acts)
        goto done;
    if (fread(sizes_u32, sizeof(uint32_t), n_layers + 1, fp) != n_layers + 1)
        goto done;
    if (fread(acts_u32, sizeof(uint32_t), n_layers, fp) != n_layers)
        goto done;

    for (uint32_t i = 0; i <= n_layers; ++i)
        sizes[i] = (size_t)sizes_u32[i];
    for (uint32_t i = 0; i < n_layers; ++i)
        acts[i] = (nn_activation)acts_u32[i];

    nn = nn_create(sizes, acts, n_layers);
    if (!nn)
        goto done;

    if (nn->input_size != input_size || nn->output_size != output_size)
    {
        nn_free(nn);
        nn = NULL;
        goto done;
    }

    if (fread(nn->norm_mean, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fread(nn->norm_std, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fread(nn->norm_y_mean, sizeof(nn_float), nn->output_size, fp) != nn->output_size ||
        fread(nn->norm_y_std, sizeof(nn_float), nn->output_size, fp) != nn->output_size)
    {
        nn_free(nn);
        nn = NULL;
        goto done;
    }

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        if (fread(L->W, sizeof(nn_float), L->n_w, fp) != L->n_w ||
            fread(L->b, sizeof(nn_float), L->n_b, fp) != L->n_b)
        {
            nn_free(nn);
            nn = NULL;
            goto done;
        }
    }

done:
    free(sizes_u32);
    free(acts_u32);
    free(sizes);
    free(acts);
    return nn;
}

nn_t *nn_load_model(const char *path)
{
    if (!path)
        return NULL;

    FILE *fp = fopen(path, "rb");
    if (!fp)
    {
        perror("nn_load_model fopen");
        return NULL;
    }

    char magic[4];
    uint32_t version;
    if (fread(magic, 1, 4, fp) != 4 || fread(&version, sizeof(uint32_t), 1, fp) != 1)
    {
        fclose(fp);
        return NULL;
    }

    if (memcmp(magic, NN_MAGIC_V2, 4) == 0 && version == NN_VERSION_V2)
    {
        uint32_t rest[3];
        if (fread(rest, sizeof(uint32_t), 3, fp) != 3)
        {
            fclose(fp);
            return NULL;
        }
        nn_t *nn = load_v2(fp, rest[0], rest[1], rest[2]);
        fclose(fp);
        return nn;
    }

    if (memcmp(magic, NN_MAGIC_V3, 4) != 0 || version != NN_VERSION_V3)
    {
        fprintf(stderr, "nn_load_model: unrecognised model format\n");
        fclose(fp);
        return NULL;
    }

    uint32_t n_layers, in_c, in_h, in_w, output_size, loss;
    if (fread(&n_layers, sizeof(uint32_t), 1, fp) != 1 ||
        fread(&in_c, sizeof(uint32_t), 1, fp) != 1 ||
        fread(&in_h, sizeof(uint32_t), 1, fp) != 1 ||
        fread(&in_w, sizeof(uint32_t), 1, fp) != 1 ||
        fread(&output_size, sizeof(uint32_t), 1, fp) != 1 ||
        fread(&loss, sizeof(uint32_t), 1, fp) != 1)
    {
        fclose(fp);
        return NULL;
    }

    nn_layer_rec *recs = (nn_layer_rec *)malloc(n_layers * sizeof(nn_layer_rec));
    if (!recs || fread(recs, sizeof(nn_layer_rec), n_layers, fp) != n_layers)
    {
        free(recs);
        fclose(fp);
        return NULL;
    }

    nn_t *nn = nn_new(in_c, in_h, in_w);
    if (!nn)
    {
        free(recs);
        fclose(fp);
        return NULL;
    }
    nn->loss = (nn_loss)loss;

    for (uint32_t l = 0; l < n_layers; ++l)
    {
        const nn_layer_rec *r = &recs[l];
        size_t units = (r->type == NN_LAYER_DENSE || r->type == NN_LAYER_CONV2D)
                           ? (size_t)r->out_c
                           : 0;
        if (add_layer_raw(nn, (nn_layer_type)r->type, (nn_activation)r->act, units,
                          r->kh, r->kw, r->sh, r->sw, r->ph, r->pw,
                          r->drop_p, r->vocab, r->embed_dim) != 0)
        {
            fprintf(stderr, "nn_load_model: cannot rebuild layer %u\n", l);
            goto fail;
        }

        const nn_layer *L = &nn->layers[nn->n_layers - 1];
        if (L->n_w != r->n_w || L->n_b != r->n_b ||
            L->out_shape.c != r->out_c || L->out_shape.h != r->out_h ||
            L->out_shape.w != r->out_w)
        {
            fprintf(stderr, "nn_load_model: layer %u shape mismatch\n", l);
            goto fail;
        }
    }

    if (nn->output_size != output_size)
    {
        fprintf(stderr, "nn_load_model: output size mismatch\n");
        goto fail;
    }
    if (!ensure_y_norm(nn))
        goto fail;

    if (fread(nn->norm_mean, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fread(nn->norm_std, sizeof(nn_float), nn->input_size, fp) != nn->input_size ||
        fread(nn->norm_y_mean, sizeof(nn_float), nn->output_size, fp) != nn->output_size ||
        fread(nn->norm_y_std, sizeof(nn_float), nn->output_size, fp) != nn->output_size)
        goto fail;

    for (size_t l = 0; l < nn->n_layers; ++l)
    {
        nn_layer *L = &nn->layers[l];
        if (L->n_w && fread(L->W, sizeof(nn_float), L->n_w, fp) != L->n_w)
            goto fail;
        if (L->n_b && fread(L->b, sizeof(nn_float), L->n_b, fp) != L->n_b)
            goto fail;
    }

    free(recs);
    fclose(fp);
    return nn;

fail:
    free(recs);
    nn_free(nn);
    fclose(fp);
    return NULL;
}
