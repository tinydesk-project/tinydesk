/*
 * td_py_nn.c - the `nn` module: bnn, a small neural-network library in C
 * (third_party/bnn, MIT), for scripts and tdui apps. Dense, convolutional,
 * pooling, dropout and embedding layers; training with SGD, momentum or
 * Adam; models saved as .bnn3 files (the library's own format).
 *
 *   import nn
 *   net = nn.Net(4)                         # input: 4 numbers, or (c, h, w)
 *   net.dense(8, 'relu').dense(3, 'softmax').loss('cross_entropy')
 *   net.fit(samples, labels, epochs=200)    -> loss of the last epoch
 *   net.predict(sample)                     -> [outputs]
 *   net.classify(sample)                    -> index of the largest output
 *   net.save('iris.bnn3');  net = nn.load('iris.bnn3')
 *
 * Samples are lists or tuples of numbers, lists of those, or buffers:
 * array('f') or another numeric array, bytes or bytearray (0..255).
 * The network's memory is the C heap, not the script's: the Python heap
 * holds only the object. Training checks for Ctrl+C after every epoch.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "extmod/vfs.h"
#include "nn.h"
#include "py/binary.h"
#include "py/mperrno.h"
#include "py/objarray.h"
#include "py/runtime.h"
#include "td_py.h"

/* ------------------------------------------------- the library's messages */

/* td_nn_io.h sends the library's printf/fprintf here. Progress lines are
 * dropped (fit runs with verbose 0); the last error is kept for the
 * exception the failed call raises. */
static char s_error[160];

void td_nn_note(int error, const char *fmt, ...)
{
    if (!error)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_error, sizeof(s_error), fmt, ap);
    va_end(ap);
    size_t n = strlen(s_error);
    while (n > 0 && s_error[n - 1] == '\n')
        s_error[--n] = '\0';
}

static NORETURN void raise_failed(const char *what)
{
    if (s_error[0])
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s"), s_error);
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: %s"), what);
}

/* ------------------------------------------------------------ names */

static const char *const s_acts[] = {"none", "relu", "sigmoid", "tanh", "leaky_relu", "softmax"};
static const char *const s_losses[] = {"mse", "cross_entropy", "binary_cross_entropy"};
static const char *const s_opts[] = {"sgd", "momentum", "adam"};
static const char *const s_kinds[] = {"dense", "conv2d", "maxpool", "avgpool", "flatten", "dropout", "embedding"};

static int pick(mp_obj_t name_in, const char *const *names, size_t count, const char *what)
{
    if (name_in == mp_const_none)
        return 0;
    const char *name = mp_obj_str_get_str(name_in);
    for (size_t i = 0; i < count; i++)
        if (strcmp(name, names[i]) == 0)
            return (int)i;
    if (strcmp(name, "linear") == 0 && names == s_acts)
        return NN_ACT_NONE;
    if (strcmp(name, "bce") == 0 && names == s_losses)
        return NN_LOSS_BINARY_CROSS_ENTROPY;
    mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: unknown %s '%s'"), what, name);
}

/* -------------------------------------------------------- the object */

enum
{
    SLOT_FIT_X,
    SLOT_FIT_Y,
    SLOT_X,
    SLOT_OUT,
    SLOTS
};

typedef struct
{
    mp_obj_base_t base;
    nn_t *net;
    bool scaled;   /* normalize() set an input scaling: fit and predict apply it */
    bool busy;     /* fit() is running (its on_epoch may call back) */
    nn_float *buf[SLOTS];   /* converted samples, in the C heap */
    size_t cap[SLOTS];      /* floats */
} net_obj_t;

static const mp_obj_type_t net_type;

static nn_float *scratch(net_obj_t *self, int slot, size_t floats)
{
    if (floats > self->cap[slot])
    {
        nn_float *p = realloc(self->buf[slot], floats * sizeof(nn_float));
        if (!p)
            mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("nn: out of memory for the samples"));
        self->buf[slot] = p;
        self->cap[slot] = floats;
    }
    return self->buf[slot];
}

static void release(net_obj_t *self, int slot)
{
    free(self->buf[slot]);
    self->buf[slot] = NULL;
    self->cap[slot] = 0;
}

static net_obj_t *net_of(mp_obj_t self_in)
{
    net_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (!self->net)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network was freed"));
    return self;
}

static net_obj_t *ready(mp_obj_t self_in)
{
    net_obj_t *self = net_of(self_in);
    if (self->net->n_layers == 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network has no layers"));
    return self;
}

static mp_obj_t wrap(nn_t *net)
{
    net_obj_t *self = mp_obj_malloc_with_finaliser(net_obj_t, &net_type);
    memset(&self->scaled, 0, sizeof(*self) - offsetof(net_obj_t, scaled));
    self->net = net;
    return MP_OBJ_FROM_PTR(self);
}

/* ------------------------------------------------- samples in and out */

static bool is_number(mp_obj_t o)
{
    return mp_obj_is_int(o) || mp_obj_is_float(o) || mp_obj_is_bool(o);
}

/* Numbers in a buffer: array('f'), array('d'), the integer arrays, bytes
 * and bytearray (0..255: a byte per input, for samples that are mostly 0
 * and 1, or pixels). Returns how many, 0 for anything else. */
static size_t buffer_count(const mp_buffer_info_t *bi)
{
    char tc = (char)bi->typecode;
    if (tc != BYTEARRAY_TYPECODE && (!tc || !strchr("fdbBhHiIlLqQ", tc)))
        return 0;
    size_t size = mp_binary_get_size('@', tc, NULL);
    return size ? bi->len / size : 0;
}

static void buffer_floats(nn_float *dst, const mp_buffer_info_t *bi, size_t n)
{
    char tc = (char)bi->typecode;
    if (tc == 'f')
        memcpy(dst, bi->buf, n * sizeof(float));
    else if (tc == 'B' || tc == BYTEARRAY_TYPECODE)
        for (size_t i = 0; i < n; i++)
            dst[i] = ((const uint8_t *)bi->buf)[i];
    else
        for (size_t i = 0; i < n; i++)
            dst[i] = (nn_float)mp_obj_get_float(mp_binary_get_val_array(tc, bi->buf, i));
}

static void read_row(mp_obj_t row, nn_float *dst, size_t width, size_t index)
{
    mp_buffer_info_t bi;
    if (!mp_obj_is_str(row) && mp_get_buffer(row, &bi, MP_BUFFER_READ))
    {
        if (buffer_count(&bi) != width)
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: sample %d must be %d numbers"), (int)index,
                              (int)width);
        buffer_floats(dst, &bi, width);
        return;
    }
    size_t len;
    mp_obj_t *items;
    mp_obj_get_array(row, &len, &items);
    if (len != width)
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: sample %d has %d values, the network takes %d"),
                          (int)index, (int)len, (int)width);
    for (size_t i = 0; i < len; i++)
        dst[i] = (nn_float)mp_obj_get_float(items[i]);
}

/* data -> rows of width floats in slot. A flat list or a buffer is one
 * row, or several back to back; a list of rows is several (*nested). */
static nn_float *read_rows(net_obj_t *self, int slot, mp_obj_t data, size_t width, size_t *rows, bool *nested)
{
    *nested = false;
    mp_buffer_info_t bi;
    if (!mp_obj_is_str(data) && mp_get_buffer(data, &bi, MP_BUFFER_READ))
    {
        size_t n = buffer_count(&bi);
        if (n == 0 || n % width)
            mp_raise_msg_varg(&mp_type_ValueError,
                              MP_ERROR_TEXT("nn: a buffer must hold samples of %d numbers (array, bytes)"), (int)width);
        nn_float *dst = scratch(self, slot, n);
        buffer_floats(dst, &bi, n);
        *rows = n / width;
        return dst;
    }
    size_t len;
    mp_obj_t *items;
    mp_obj_get_array(data, &len, &items);
    if (len == 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: no samples"));
    if (is_number(items[0]))
    {
        if (len % width)
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: %d values, the network takes %d per sample"),
                              (int)len, (int)width);
        nn_float *dst = scratch(self, slot, len);
        for (size_t i = 0; i < len; i++)
            dst[i] = (nn_float)mp_obj_get_float(items[i]);
        *rows = len / width;
        return dst;
    }
    nn_float *dst = scratch(self, slot, len * width);
    for (size_t r = 0; r < len; r++)
        read_row(items[r], dst + r * width, width, r);
    *rows = len;
    *nested = true;
    return dst;
}

static void set_label(nn_float *dst, size_t out, size_t i, mp_int_t label)
{
    if (label < 0 || (size_t)label >= out)
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: label %d of sample %d is not 0..%d"), (int)label,
                          (int)i, (int)out - 1);
    dst[i * out + (size_t)label] = 1.0f;
}

/* Targets for n samples: rows of the output size, or, for a network with
 * several outputs, one class index per sample (one-hot): a list or tuple
 * of ints, or bytes, a bytearray or an integer array of n. */
static nn_float *read_targets(net_obj_t *self, mp_obj_t data, size_t n)
{
    size_t out = self->net->output_size;
    size_t len;
    mp_obj_t *items;
    if (out > 1 && (mp_obj_is_type(data, &mp_type_list) || mp_obj_is_type(data, &mp_type_tuple)))
    {
        mp_obj_get_array(data, &len, &items);
        if (len == n && len > 0 && mp_obj_is_int(items[0]))
        {
            nn_float *dst = scratch(self, SLOT_FIT_Y, n * out);
            memset(dst, 0, n * out * sizeof(nn_float));
            for (size_t i = 0; i < n; i++)
                set_label(dst, out, i, mp_obj_get_int(items[i]));
            return dst;
        }
    }
    mp_buffer_info_t bi;
    if (out > 1 && !mp_obj_is_str(data) && mp_get_buffer(data, &bi, MP_BUFFER_READ) && buffer_count(&bi) == n)
    {
        char tc = (char)bi.typecode;
        if (tc == BYTEARRAY_TYPECODE || (tc && strchr("bBhHiIlLqQ", tc)))
        {
            nn_float *dst = scratch(self, SLOT_FIT_Y, n * out);
            memset(dst, 0, n * out * sizeof(nn_float));
            for (size_t i = 0; i < n; i++)
                set_label(dst, out, i, mp_obj_get_int(mp_binary_get_val_array(tc, bi.buf, i)));
            return dst;
        }
    }
    size_t rows;
    bool nested;
    nn_float *dst = read_rows(self, SLOT_FIT_Y, data, out, &rows, &nested);
    if (rows != n)
        mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("nn: %d samples but %d targets"), (int)n, (int)rows);
    return dst;
}

static mp_obj_t floats(const nn_float *v, size_t n)
{
    mp_obj_t list = mp_obj_new_list(n, NULL);
    mp_obj_list_t *l = MP_OBJ_TO_PTR(list);
    for (size_t i = 0; i < n; i++)
        l->items[i] = mp_obj_new_float(v[i]);
    return list;
}

static mp_obj_t shape_tuple(nn_shape s)
{
    mp_obj_t t[3] = {MP_OBJ_NEW_SMALL_INT(s.c), MP_OBJ_NEW_SMALL_INT(s.h), MP_OBJ_NEW_SMALL_INT(s.w)};
    return mp_obj_new_tuple(3, t);
}

/* An int, or a pair (h, w), or 'same' for a padding (k // 2). */
static void pair(mp_obj_t o, size_t *a, size_t *b, const size_t *kernel)
{
    if (kernel && mp_obj_is_str(o) && strcmp(mp_obj_str_get_str(o), "same") == 0)
    {
        *a = kernel[0] / 2;
        *b = kernel[1] / 2;
        return;
    }
    if (mp_obj_is_int(o))
    {
        mp_int_t v = mp_obj_get_int(o);
        if (v < 0)
            mp_raise_ValueError(MP_ERROR_TEXT("nn: sizes cannot be negative"));
        *a = *b = (size_t)v;
        return;
    }
    size_t len;
    mp_obj_t *items;
    mp_obj_get_array(o, &len, &items);
    if (len != 2)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: expected a number or (height, width)"));
    mp_int_t h = mp_obj_get_int(items[0]), w = mp_obj_get_int(items[1]);
    if (h < 0 || w < 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: sizes cannot be negative"));
    *a = (size_t)h;
    *b = (size_t)w;
}

/* --------------------------------------------------- building a network */

/* Net(inputs): an int n is (n, 1, 1); (h, w) is one channel; or (c, h, w). */
static mp_obj_t net_make_new(const mp_obj_type_t *type, size_t n_args, size_t n_kw, const mp_obj_t *args)
{
    (void)type;
    mp_arg_check_num(n_args, n_kw, 1, 1, false);
    size_t c = 1, h = 1, w = 1;
    if (mp_obj_is_int(args[0]))
    {
        mp_int_t v = mp_obj_get_int(args[0]);
        if (v <= 0)
            mp_raise_ValueError(MP_ERROR_TEXT("nn: input sizes must be positive"));
        c = (size_t)v;
    }
    else
    {
        size_t len;
        mp_obj_t *items;
        mp_obj_get_array(args[0], &len, &items);
        if (len < 1 || len > 3)
            mp_raise_ValueError(MP_ERROR_TEXT("nn: inputs are n, (h, w) or (c, h, w)"));
        mp_int_t v[3] = {1, 1, 1};
        for (size_t i = 0; i < len; i++)
            v[3 - len + i] = mp_obj_get_int(items[i]);
        if (len == 1)
            v[0] = v[2], v[2] = 1;
        if (v[0] <= 0 || v[1] <= 0 || v[2] <= 0)
            mp_raise_ValueError(MP_ERROR_TEXT("nn: input sizes must be positive"));
        c = (size_t)v[0], h = (size_t)v[1], w = (size_t)v[2];
    }
    s_error[0] = '\0';
    nn_t *net = nn_new(c, h, w);
    if (!net)
        mp_raise_msg(&mp_type_MemoryError, MP_ERROR_TEXT("nn: out of memory"));
    return wrap(net);
}

/* Every layer method returns the network, so they chain. */
static mp_obj_t added(net_obj_t *self, mp_obj_t self_in, int rc)
{
    if (rc != 0)
        raise_failed("this layer does not fit the network's shape");
    return self_in;
}

static net_obj_t *for_layer(mp_obj_t self_in)
{
    net_obj_t *self = net_of(self_in);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    /* Gradients and optimizer moments are per layer: start them over. */
    nn_free_training_state(self->net);
    s_error[0] = '\0';
    return self;
}

static mp_obj_t net_dense(size_t n_args, const mp_obj_t *args)
{
    net_obj_t *self = for_layer(args[0]);
    mp_int_t units = mp_obj_get_int(args[1]);
    if (units <= 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: a layer needs at least one unit"));
    int act = pick(n_args > 2 ? args[2] : mp_const_none, s_acts, MP_ARRAY_SIZE(s_acts), "activation");
    return added(self, args[0], nn_add_dense(self->net, (size_t)units, (nn_activation)act));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(net_dense_obj, 2, 3, net_dense);

/* conv2d(filters, k, stride=1, pad=0, act=None): k, stride, pad are an int
 * or (h, w); pad='same' keeps the size for odd k. */
static mp_obj_t net_conv2d(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum
    {
        A_filters,
        A_k,
        A_stride,
        A_pad,
        A_act
    };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_filters, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0}},
        {MP_QSTR_k, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_stride, MP_ARG_OBJ, {.u_obj = MP_OBJ_NEW_SMALL_INT(1)}},
        {MP_QSTR_pad, MP_ARG_OBJ, {.u_obj = MP_OBJ_NEW_SMALL_INT(0)}},
        {MP_QSTR_act, MP_ARG_OBJ, {.u_obj = mp_const_none}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    net_obj_t *self = for_layer(pos[0]);
    if (a[A_filters].u_int <= 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: a layer needs at least one filter"));
    size_t k[2], s[2], p[2];
    pair(a[A_k].u_obj, &k[0], &k[1], NULL);
    pair(a[A_stride].u_obj, &s[0], &s[1], NULL);
    pair(a[A_pad].u_obj, &p[0], &p[1], k);
    if (!k[0] || !k[1] || !s[0] || !s[1])
        mp_raise_ValueError(MP_ERROR_TEXT("nn: kernel and stride must be at least 1"));
    int act = pick(a[A_act].u_obj, s_acts, MP_ARRAY_SIZE(s_acts), "activation");
    return added(self, pos[0],
                 nn_add_conv2d(self->net, (size_t)a[A_filters].u_int, k[0], k[1], s[0], s[1], p[0], p[1],
                               (nn_activation)act));
}
static MP_DEFINE_CONST_FUN_OBJ_KW(net_conv2d_obj, 3, net_conv2d);

/* conv1d(filters, k, stride=1, pad=0, act=None): along the width, for
 * sequences (after embedding()). */
static mp_obj_t net_conv1d(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum
    {
        A_filters,
        A_k,
        A_stride,
        A_pad,
        A_act
    };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_filters, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0}},
        {MP_QSTR_k, MP_ARG_REQUIRED | MP_ARG_INT, {.u_int = 0}},
        {MP_QSTR_stride, MP_ARG_INT, {.u_int = 1}},
        {MP_QSTR_pad, MP_ARG_INT, {.u_int = 0}},
        {MP_QSTR_act, MP_ARG_OBJ, {.u_obj = mp_const_none}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    net_obj_t *self = for_layer(pos[0]);
    if (a[A_filters].u_int <= 0 || a[A_k].u_int <= 0 || a[A_stride].u_int <= 0 || a[A_pad].u_int < 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: filters, k and stride must be at least 1"));
    int act = pick(a[A_act].u_obj, s_acts, MP_ARRAY_SIZE(s_acts), "activation");
    return added(self, pos[0],
                 nn_add_conv1d(self->net, (size_t)a[A_filters].u_int, (size_t)a[A_k].u_int,
                               (size_t)a[A_stride].u_int, (size_t)a[A_pad].u_int, (nn_activation)act));
}
static MP_DEFINE_CONST_FUN_OBJ_KW(net_conv1d_obj, 3, net_conv1d);

/* maxpool(k=2, stride=k) and avgpool: k and stride an int or (h, w). */
static mp_obj_t pool(size_t n_args, const mp_obj_t *args, bool max)
{
    net_obj_t *self = for_layer(args[0]);
    size_t k[2] = {2, 2}, s[2];
    if (n_args > 1)
        pair(args[1], &k[0], &k[1], NULL);
    s[0] = k[0], s[1] = k[1];
    if (n_args > 2 && args[2] != mp_const_none)
        pair(args[2], &s[0], &s[1], NULL);
    if (!k[0] || !k[1] || !s[0] || !s[1])
        mp_raise_ValueError(MP_ERROR_TEXT("nn: kernel and stride must be at least 1"));
    int rc = max ? nn_add_maxpool2d(self->net, k[0], k[1], s[0], s[1])
                 : nn_add_avgpool2d(self->net, k[0], k[1], s[0], s[1]);
    return added(self, args[0], rc);
}
static mp_obj_t net_maxpool(size_t n_args, const mp_obj_t *args)
{
    return pool(n_args, args, true);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(net_maxpool_obj, 1, 3, net_maxpool);
static mp_obj_t net_avgpool(size_t n_args, const mp_obj_t *args)
{
    return pool(n_args, args, false);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(net_avgpool_obj, 1, 3, net_avgpool);

static mp_obj_t net_global_maxpool(mp_obj_t self_in)
{
    net_obj_t *self = for_layer(self_in);
    return added(self, self_in, nn_add_global_maxpool(self->net));
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_global_maxpool_obj, net_global_maxpool);

static mp_obj_t net_global_avgpool(mp_obj_t self_in)
{
    net_obj_t *self = for_layer(self_in);
    return added(self, self_in, nn_add_global_avgpool(self->net));
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_global_avgpool_obj, net_global_avgpool);

static mp_obj_t net_flatten(mp_obj_t self_in)
{
    net_obj_t *self = for_layer(self_in);
    return added(self, self_in, nn_add_flatten(self->net));
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_flatten_obj, net_flatten);

static mp_obj_t net_dropout(mp_obj_t self_in, mp_obj_t p_in)
{
    net_obj_t *self = for_layer(self_in);
    mp_float_t p = mp_obj_get_float(p_in);
    if (!(p >= 0 && p < 1))
        mp_raise_ValueError(MP_ERROR_TEXT("nn: dropout must be at least 0 and below 1"));
    return added(self, self_in, nn_add_dropout(self->net, (nn_float)p));
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_dropout_obj, net_dropout);

/* embedding(vocab, dim): the first layer; the input is that many token ids. */
static mp_obj_t net_embedding(mp_obj_t self_in, mp_obj_t vocab_in, mp_obj_t dim_in)
{
    net_obj_t *self = for_layer(self_in);
    mp_int_t vocab = mp_obj_get_int(vocab_in), dim = mp_obj_get_int(dim_in);
    if (vocab <= 0 || dim <= 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: vocab and dim must be positive"));
    nn_t *net = self->net;
    /* Net(n) means n token ids: the library wants them along the width. */
    if (net->n_layers == 0 && net->input_shape.h == 1 && net->input_shape.w == 1)
        net->input_shape = (nn_shape){1, 1, net->input_shape.c};
    return added(self, self_in, nn_add_embedding(net, (size_t)vocab, (size_t)dim));
}
static MP_DEFINE_CONST_FUN_OBJ_3(net_embedding_obj, net_embedding);

static mp_obj_t net_loss(mp_obj_t self_in, mp_obj_t name)
{
    net_obj_t *self = for_layer(self_in);
    nn_set_loss(self->net, (nn_loss)pick(name, s_losses, MP_ARRAY_SIZE(s_losses), "loss"));
    return self_in;
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_loss_obj, net_loss);

/* --------------------------------------------------------- training */

/* normalize(samples): learn each input's mean and spread from samples;
 * from then on fit, predict and evaluate scale inputs with it, and save()
 * keeps it in the model file. */
static mp_obj_t net_normalize(mp_obj_t self_in, mp_obj_t x_in)
{
    net_obj_t *self = net_of(self_in);
    size_t n;
    bool nested;
    nn_float *x = read_rows(self, SLOT_X, x_in, self->net->input_size, &n, &nested);
    s_error[0] = '\0';
    nn_normalize_fit(self->net, x, n);
    if (s_error[0])
        raise_failed("normalize failed");
    self->scaled = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_normalize_obj, net_normalize);

/* fit(samples, targets, epochs=10, batch=32, lr=0.001, opt='adam',
 *     decay=1.0, l2=0.0, clip=0.0, momentum=0.9, shuffle=True,
 *     on_epoch=None) -> the last epoch's mean loss.
 * targets: rows of the output size, or class indexes for a network with
 * several outputs. on_epoch(epoch, loss) runs after every epoch; returning
 * False stops. */
static mp_obj_t net_fit(size_t n_args, const mp_obj_t *pos, mp_map_t *kw)
{
    enum
    {
        A_x,
        A_y,
        A_epochs,
        A_batch,
        A_lr,
        A_opt,
        A_decay,
        A_l2,
        A_clip,
        A_momentum,
        A_shuffle,
        A_on_epoch
    };
    static const mp_arg_t allowed[] = {
        {MP_QSTR_x, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_y, MP_ARG_REQUIRED | MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_epochs, MP_ARG_INT, {.u_int = 10}},
        {MP_QSTR_batch, MP_ARG_INT, {.u_int = 32}},
        {MP_QSTR_lr, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_opt, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_decay, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_l2, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_clip, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_momentum, MP_ARG_OBJ, {.u_obj = MP_OBJ_NULL}},
        {MP_QSTR_shuffle, MP_ARG_BOOL, {.u_bool = true}},
        {MP_QSTR_on_epoch, MP_ARG_OBJ, {.u_obj = mp_const_none}},
    };
    mp_arg_val_t a[MP_ARRAY_SIZE(allowed)];
    mp_arg_parse_all(n_args - 1, pos + 1, kw, MP_ARRAY_SIZE(allowed), allowed, a);
    net_obj_t *self = ready(pos[0]);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    nn_t *net = self->net;

    nn_train_cfg cfg = nn_train_cfg_default();
    cfg.epochs = 1;   /* one at a time: Ctrl+C and on_epoch between them */
    cfg.verbose = 0;
    cfg.lr_decay = 1.0f;
    if (a[A_batch].u_int < 1 || a[A_epochs].u_int < 0)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: batch must be at least 1"));
    cfg.batch_size = (size_t)a[A_batch].u_int;
    if (a[A_lr].u_obj != MP_OBJ_NULL)
        cfg.lr = (nn_float)mp_obj_get_float(a[A_lr].u_obj);
    if (a[A_opt].u_obj != MP_OBJ_NULL)
        cfg.opt = (nn_optimizer)pick(a[A_opt].u_obj, s_opts, MP_ARRAY_SIZE(s_opts), "optimizer");
    nn_float decay = a[A_decay].u_obj != MP_OBJ_NULL ? (nn_float)mp_obj_get_float(a[A_decay].u_obj) : 1.0f;
    if (a[A_l2].u_obj != MP_OBJ_NULL)
        cfg.l2 = (nn_float)mp_obj_get_float(a[A_l2].u_obj);
    if (a[A_clip].u_obj != MP_OBJ_NULL)
        cfg.grad_clip = (nn_float)mp_obj_get_float(a[A_clip].u_obj);
    if (a[A_momentum].u_obj != MP_OBJ_NULL)
        cfg.momentum = (nn_float)mp_obj_get_float(a[A_momentum].u_obj);
    cfg.shuffle = a[A_shuffle].u_bool;
    mp_obj_t on_epoch = a[A_on_epoch].u_obj;

    size_t n;
    bool nested;
    nn_float *x = read_rows(self, SLOT_FIT_X, a[A_x].u_obj, net->input_size, &n, &nested);
    nn_float *y = read_targets(self, a[A_y].u_obj, n);
    if (self->scaled)
        nn_normalize_dataset(net, x, n);

    nn_float loss = 0;
    self->busy = true;
    nlr_buf_t nlr;
    if (nlr_push(&nlr) == 0)
    {
        for (mp_int_t e = 0; e < a[A_epochs].u_int; e++)
        {
            s_error[0] = '\0';
            loss = nn_fit(net, x, y, n, &cfg);
            if (s_error[0])
                raise_failed("training failed");
            cfg.lr *= decay;
            if (on_epoch != mp_const_none &&
                mp_call_function_2(on_epoch, mp_obj_new_int(e + 1), mp_obj_new_float(loss)) == mp_const_false)
                break;
            mp_handle_pending(MP_HANDLE_PENDING_CALLBACKS_AND_EXCEPTIONS);   /* Ctrl+C */
        }
        nlr_pop();
    }
    else
    {
        self->busy = false;
        nlr_jump(nlr.ret_val);
    }
    self->busy = false;
    release(self, SLOT_FIT_X);
    release(self, SLOT_FIT_Y);
    return mp_obj_new_float(loss);
}
static MP_DEFINE_CONST_FUN_OBJ_KW(net_fit_obj, 3, net_fit);

/* train(sample, target, lr=0.01): one step of plain SGD on one sample. */
static mp_obj_t net_train(size_t n_args, const mp_obj_t *args)
{
    net_obj_t *self = ready(args[0]);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    nn_t *net = self->net;
    size_t n;
    bool nested;
    nn_float *x = read_rows(self, SLOT_FIT_X, args[1], net->input_size, &n, &nested);
    if (n != 1)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: train() takes one sample"));
    nn_float *y = read_targets(self, mp_obj_is_int(args[2]) ? mp_obj_new_list(1, (mp_obj_t *)&args[2]) : args[2], 1);
    if (self->scaled)
        nn_normalize_dataset(net, x, 1);
    nn_float lr = n_args > 3 ? (nn_float)mp_obj_get_float(args[3]) : 0.01f;
    nn_train_sample(net, x, y, lr);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(net_train_obj, 3, 4, net_train);

/* -------------------------------------------------------- inference */

static nn_float *inputs(net_obj_t *self, mp_obj_t x_in, size_t *n, bool *nested)
{
    nn_float *x = read_rows(self, SLOT_X, x_in, self->net->input_size, n, nested);
    if (self->scaled)
        nn_normalize_dataset(self->net, x, *n);
    return x;
}

/* predict(sample) -> [outputs]; predict([sample, ...]) -> [[outputs], ...] */
static mp_obj_t net_predict(mp_obj_t self_in, mp_obj_t x_in)
{
    net_obj_t *self = ready(self_in);
    nn_t *net = self->net;
    size_t n;
    bool nested;
    nn_float *x = inputs(self, x_in, &n, &nested);
    nn_float *out = scratch(self, SLOT_OUT, net->output_size);
    if (n == 1 && !nested)
    {
        nn_predict(net, x, out);
        return floats(out, net->output_size);
    }
    mp_obj_t list = mp_obj_new_list(n, NULL);
    mp_obj_list_t *l = MP_OBJ_TO_PTR(list);
    for (size_t i = 0; i < n; i++)
    {
        nn_predict(net, x + i * net->input_size, out);
        l->items[i] = floats(out, net->output_size);
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_predict_obj, net_predict);

/* classify(sample) -> index of the largest output (a list for several). */
static mp_obj_t net_classify(mp_obj_t self_in, mp_obj_t x_in)
{
    net_obj_t *self = ready(self_in);
    nn_t *net = self->net;
    size_t n;
    bool nested;
    nn_float *x = inputs(self, x_in, &n, &nested);
    if (n == 1 && !nested)
        return MP_OBJ_NEW_SMALL_INT(nn_predict_class(net, x));
    mp_obj_t list = mp_obj_new_list(n, NULL);
    mp_obj_list_t *l = MP_OBJ_TO_PTR(list);
    for (size_t i = 0; i < n; i++)
        l->items[i] = MP_OBJ_NEW_SMALL_INT(nn_predict_class(net, x + i * net->input_size));
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_classify_obj, net_classify);

/* evaluate(samples, targets) -> mean loss; accuracy(...) -> 0..1 */
static mp_obj_t score(mp_obj_t self_in, mp_obj_t x_in, mp_obj_t y_in, bool accuracy)
{
    net_obj_t *self = ready(self_in);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    size_t n;
    bool nested;
    nn_float *x = read_rows(self, SLOT_FIT_X, x_in, self->net->input_size, &n, &nested);
    nn_float *y = read_targets(self, y_in, n);
    if (self->scaled)
        nn_normalize_dataset(self->net, x, n);
    nn_float v = accuracy ? nn_accuracy(self->net, x, y, n) : nn_evaluate(self->net, x, y, n);
    release(self, SLOT_FIT_X);
    release(self, SLOT_FIT_Y);
    return mp_obj_new_float(v);
}
static mp_obj_t net_evaluate(mp_obj_t self_in, mp_obj_t x_in, mp_obj_t y_in)
{
    return score(self_in, x_in, y_in, false);
}
static MP_DEFINE_CONST_FUN_OBJ_3(net_evaluate_obj, net_evaluate);
static mp_obj_t net_accuracy(mp_obj_t self_in, mp_obj_t x_in, mp_obj_t y_in)
{
    return score(self_in, x_in, y_in, true);
}
static MP_DEFINE_CONST_FUN_OBJ_3(net_accuracy_obj, net_accuracy);

/* ------------------------------------------------- files and the rest */

/* A TinyDesk path (absolute, or relative to the script's current folder)
 * -> the real file, by the shell's rules. */
static void real_path(mp_obj_t path_in, char *real, size_t cap)
{
    const char *path = mp_obj_str_get_str(path_in);
    char joined[TDSH_MAX_PATH * 2];
    int n;
    if (path[0] == '/')
        n = snprintf(joined, sizeof(joined), "%s", path);
    else
    {
        const char *cwd = mp_obj_str_get_str(mp_vfs_getcwd());
        n = snprintf(joined, sizeof(joined), "%s/%s", strcmp(cwd, "/") ? cwd : "", path);
    }
    if (n < 0 || (size_t)n >= sizeof(joined))
        mp_raise_OSError(ENAMETOOLONG);
    tdsh_session_t *session = td_py_session();
    int rc = session ? tdsh_path_to_real(session, joined, real, cap, NULL, 0) : -MP_EIO;
    if (rc)
        mp_raise_OSError(-rc);
}

static mp_obj_t net_save(mp_obj_t self_in, mp_obj_t path_in)
{
    net_obj_t *self = ready(self_in);
    char real[TDSH_MAX_PATH];
    real_path(path_in, real, sizeof(real));
    s_error[0] = '\0';
    if (nn_save_model(self->net, real) != 0)
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("nn: cannot write %s"), mp_obj_str_get_str(path_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(net_save_obj, net_save);

/* load(path) -> Net: a .bnn3 model (or the older dense-only .bnn2). */
static mp_obj_t mod_load(mp_obj_t path_in)
{
    char real[TDSH_MAX_PATH];
    real_path(path_in, real, sizeof(real));
    FILE *f = fopen(real, "rb");   /* a missing file is an OSError, as for open() */
    if (!f)
        mp_raise_OSError(errno);
    fclose(f);
    s_error[0] = '\0';
    nn_t *net = nn_load_model(real);
    if (!net)
    {
        if (s_error[0])
            mp_raise_msg_varg(&mp_type_ValueError, MP_ERROR_TEXT("%s"), s_error);
        mp_raise_msg_varg(&mp_type_OSError, MP_ERROR_TEXT("nn: cannot read %s"), mp_obj_str_get_str(path_in));
    }
    mp_obj_t o = wrap(net);
    net_obj_t *self = MP_OBJ_TO_PTR(o);
    for (size_t i = 0; i < net->input_size && net->norm_mean && net->norm_std; i++)
        if (net->norm_mean[i] != 0.0f || net->norm_std[i] != 1.0f)
        {
            self->scaled = true;
            break;
        }
    return o;
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_load_obj, mod_load);

/* layers() -> [(kind, activation, (c, h, w) out, parameters), ...] */
static mp_obj_t net_layers(mp_obj_t self_in)
{
    nn_t *net = net_of(self_in)->net;
    mp_obj_t list = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < net->n_layers; i++)
    {
        const nn_layer *L = &net->layers[i];
        mp_obj_t t[4] = {
            mp_obj_new_str_from_cstr((size_t)L->type < MP_ARRAY_SIZE(s_kinds) ? s_kinds[L->type] : "?"),
            mp_obj_new_str_from_cstr((size_t)L->act < MP_ARRAY_SIZE(s_acts) ? s_acts[L->act] : "?"),
            shape_tuple(L->out_shape),
            mp_obj_new_int_from_uint(L->n_w + L->n_b),
        };
        mp_obj_list_append(list, mp_obj_new_tuple(4, t));
    }
    return list;
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_layers_obj, net_layers);

/* free_training(): drop what training keeps between fit() calls (gradients,
 * optimizer moments: up to three times the weights); the weights stay, and
 * the next fit() starts that state afresh. */
static mp_obj_t net_free_training(mp_obj_t self_in)
{
    net_obj_t *self = net_of(self_in);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    nn_free_training_state(self->net);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_free_training_obj, net_free_training);

/* free(): give the network's memory back now, not when collected. */
static mp_obj_t net_free(mp_obj_t self_in)
{
    net_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->busy)
        mp_raise_ValueError(MP_ERROR_TEXT("nn: the network is training"));
    for (int s = 0; s < SLOTS; s++)
        release(self, s);
    if (self->net)
        nn_free(self->net);
    self->net = NULL;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_free_obj, net_free);

static mp_obj_t net_del(mp_obj_t self_in)
{
    net_obj_t *self = MP_OBJ_TO_PTR(self_in);
    self->busy = false;
    return net_free(self_in);
}
static MP_DEFINE_CONST_FUN_OBJ_1(net_del_obj, net_del);

static void net_print(const mp_print_t *print, mp_obj_t self_in, mp_print_kind_t kind)
{
    (void)kind;
    net_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (!self->net)
    {
        mp_print_str(print, "<nn.Net, freed>");
        return;
    }
    nn_t *net = self->net;
    mp_printf(print, "<nn.Net (%u, %u, %u)", (unsigned)net->input_shape.c, (unsigned)net->input_shape.h,
              (unsigned)net->input_shape.w);
    for (size_t i = 0; i < net->n_layers; i++)
    {
        const nn_layer *L = &net->layers[i];
        mp_printf(print, " -> %s", (size_t)L->type < MP_ARRAY_SIZE(s_kinds) ? s_kinds[L->type] : "?");
        if (L->type == NN_LAYER_DENSE || L->type == NN_LAYER_CONV2D)
            mp_printf(print, " %u", (unsigned)(L->type == NN_LAYER_DENSE ? L->out_size : L->out_shape.c));
        if (L->act != NN_ACT_NONE && (size_t)L->act < MP_ARRAY_SIZE(s_acts))
            mp_printf(print, " %s", s_acts[L->act]);
    }
    mp_printf(print, ", %u parameters>", (unsigned)nn_num_params(net));
}

/* Attributes: inputs, outputs (sizes), shape (c, h, w), params, memory. */
static void net_attr(mp_obj_t self_in, qstr attr, mp_obj_t *dest)
{
    if (dest[0] != MP_OBJ_NULL)
        return;   /* read-only */
    net_obj_t *self = MP_OBJ_TO_PTR(self_in);
    if (self->net)
    {
        nn_t *net = self->net;
        switch (attr)
        {
        case MP_QSTR_inputs:
            dest[0] = mp_obj_new_int_from_uint(net->input_size);
            return;
        case MP_QSTR_outputs:
            dest[0] = mp_obj_new_int_from_uint(net->output_size);
            return;
        case MP_QSTR_shape:
            dest[0] = shape_tuple(net->input_shape);
            return;
        case MP_QSTR_params:
            dest[0] = mp_obj_new_int_from_uint(nn_num_params(net));
            return;
        case MP_QSTR_memory:
            dest[0] = mp_obj_new_int_from_uint(nn_memory_bytes(net));
            return;
        default:
            break;
        }
    }
    dest[1] = MP_OBJ_SENTINEL;   /* the methods */
}

static const mp_rom_map_elem_t net_locals_table[] = {
    {MP_ROM_QSTR(MP_QSTR_dense), MP_ROM_PTR(&net_dense_obj)},
    {MP_ROM_QSTR(MP_QSTR_conv2d), MP_ROM_PTR(&net_conv2d_obj)},
    {MP_ROM_QSTR(MP_QSTR_conv1d), MP_ROM_PTR(&net_conv1d_obj)},
    {MP_ROM_QSTR(MP_QSTR_maxpool), MP_ROM_PTR(&net_maxpool_obj)},
    {MP_ROM_QSTR(MP_QSTR_avgpool), MP_ROM_PTR(&net_avgpool_obj)},
    {MP_ROM_QSTR(MP_QSTR_global_maxpool), MP_ROM_PTR(&net_global_maxpool_obj)},
    {MP_ROM_QSTR(MP_QSTR_global_avgpool), MP_ROM_PTR(&net_global_avgpool_obj)},
    {MP_ROM_QSTR(MP_QSTR_flatten), MP_ROM_PTR(&net_flatten_obj)},
    {MP_ROM_QSTR(MP_QSTR_dropout), MP_ROM_PTR(&net_dropout_obj)},
    {MP_ROM_QSTR(MP_QSTR_embedding), MP_ROM_PTR(&net_embedding_obj)},
    {MP_ROM_QSTR(MP_QSTR_loss), MP_ROM_PTR(&net_loss_obj)},
    {MP_ROM_QSTR(MP_QSTR_normalize), MP_ROM_PTR(&net_normalize_obj)},
    {MP_ROM_QSTR(MP_QSTR_fit), MP_ROM_PTR(&net_fit_obj)},
    {MP_ROM_QSTR(MP_QSTR_train), MP_ROM_PTR(&net_train_obj)},
    {MP_ROM_QSTR(MP_QSTR_predict), MP_ROM_PTR(&net_predict_obj)},
    {MP_ROM_QSTR(MP_QSTR_classify), MP_ROM_PTR(&net_classify_obj)},
    {MP_ROM_QSTR(MP_QSTR_evaluate), MP_ROM_PTR(&net_evaluate_obj)},
    {MP_ROM_QSTR(MP_QSTR_accuracy), MP_ROM_PTR(&net_accuracy_obj)},
    {MP_ROM_QSTR(MP_QSTR_save), MP_ROM_PTR(&net_save_obj)},
    {MP_ROM_QSTR(MP_QSTR_layers), MP_ROM_PTR(&net_layers_obj)},
    {MP_ROM_QSTR(MP_QSTR_free_training), MP_ROM_PTR(&net_free_training_obj)},
    {MP_ROM_QSTR(MP_QSTR_free), MP_ROM_PTR(&net_free_obj)},
    {MP_ROM_QSTR(MP_QSTR___del__), MP_ROM_PTR(&net_del_obj)},
};
static MP_DEFINE_CONST_DICT(net_locals_dict, net_locals_table);

static MP_DEFINE_CONST_OBJ_TYPE(net_type, MP_QSTR_Net, MP_TYPE_FLAG_NONE, make_new, net_make_new, print, net_print,
                                attr, net_attr, locals_dict, &net_locals_dict);

/* seed(n): weights, shuffling and dropout repeat for the same n; 0 seeds
 * from the clock. Without it every run starts the same. */
static mp_obj_t mod_seed(mp_obj_t n_in)
{
    nn_seed((uint64_t)mp_obj_get_int_truncated(n_in));
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_seed_obj, mod_seed);

static const mp_rom_map_elem_t nn_module_table[] = {
    {MP_ROM_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_nn)},
    {MP_ROM_QSTR(MP_QSTR_Net), MP_ROM_PTR(&net_type)},
    {MP_ROM_QSTR(MP_QSTR_load), MP_ROM_PTR(&mod_load_obj)},
    {MP_ROM_QSTR(MP_QSTR_seed), MP_ROM_PTR(&mod_seed_obj)},
};
static MP_DEFINE_CONST_DICT(nn_module_globals, nn_module_table);

const mp_obj_module_t td_py_nn_module = {
    .base = {&mp_type_module},
    .globals = (mp_obj_dict_t *)&nn_module_globals,
};
MP_REGISTER_MODULE(MP_QSTR_nn, td_py_nn_module);
