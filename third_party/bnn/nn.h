/* nn.h - tiny neural network library in C
 *
 * One engine, two shapes of network:
 *   - Dense (MLP) stacks, exactly as before.
 *   - Convolutional stacks (Conv2D / pooling / embedding / dropout).
 *
 * A pure-dense network built with this engine allocates the *same* buffers as
 * the original MLP-only version (W, b, z, a, delta per layer -- nothing else),
 * so the CNN support is free in memory terms unless a CNN feature is used.
 * Gradient accumulators and optimizer state are allocated lazily, only when
 * mini-batch training or a stateful optimizer actually needs them.
 *
 * Tensor layout is channel-major (CHW):
 *     index(c,y,x) = (c * H + y) * W + x
 *
 * Everything is single precision (nn_float) and heap allocated; there are no
 * external dependencies beyond libc + libm.
 */
#ifndef NN_H
#define NN_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef float nn_float;

/* ===================== Activations ===================== */
/* Values 0..2 are frozen: legacy "BNN2" model files store them on disk. */
typedef enum {
    NN_ACT_NONE = 0,
    NN_ACT_RELU = 1,
    NN_ACT_SIGMOID = 2,
    NN_ACT_TANH = 3,
    NN_ACT_LEAKY_RELU = 4,  /* slope 0.01 for z < 0 */
    NN_ACT_SOFTMAX = 5      /* vector activation; pair with NN_LOSS_CROSS_ENTROPY */
} nn_activation;

/* ===================== Layer kinds ===================== */
typedef enum {
    NN_LAYER_DENSE = 0,
    NN_LAYER_CONV2D = 1,
    NN_LAYER_MAXPOOL2D = 2,
    NN_LAYER_AVGPOOL2D = 3,
    NN_LAYER_FLATTEN = 4,
    NN_LAYER_DROPOUT = 5,
    NN_LAYER_EMBEDDING = 6   /* token ids -> vectors; must be the first layer */
} nn_layer_type;

/* ===================== Losses / optimizers ===================== */
typedef enum {
    NN_LOSS_MSE = 0,                  /* 0.5 * sum (a - y)^2 */
    NN_LOSS_CROSS_ENTROPY = 1,        /* -sum y*log(a); use with NN_ACT_SOFTMAX */
    NN_LOSS_BINARY_CROSS_ENTROPY = 2  /* use with NN_ACT_SIGMOID */
} nn_loss;

typedef enum {
    NN_OPT_SGD = 0,
    NN_OPT_MOMENTUM = 1,
    NN_OPT_ADAM = 2
} nn_optimizer;

/* ===================== Shapes ===================== */
typedef struct {
    size_t c;  /* channels */
    size_t h;  /* height   */
    size_t w;  /* width    */
} nn_shape;

static inline size_t nn_shape_size(nn_shape s) { return s.c * s.h * s.w; }

/* ===================== Layer ===================== */
typedef struct {
    nn_layer_type type;
    nn_activation act;

    nn_shape in_shape;
    nn_shape out_shape;
    size_t in_size;     /* nn_shape_size(in_shape)  */
    size_t out_size;    /* nn_shape_size(out_shape) */

    /* Parameters (NULL for parameter-free layers). */
    nn_float *W;
    nn_float *b;
    size_t n_w;
    size_t n_b;

    /* Forward / backward caches (always present). */
    nn_float *z;      /* [out_size] pre-activation */
    nn_float *a;      /* [out_size] activation     */
    nn_float *delta;  /* [out_size] dL/dz          */

    /* Lazily allocated: mini-batch gradient accumulators. */
    nn_float *dW;
    nn_float *db;

    /* Lazily allocated: optimizer state (momentum / Adam moments). */
    nn_float *m_w, *m_b;
    nn_float *v_w, *v_b;

    /* Conv / pooling hyper-parameters. */
    size_t kh, kw;              /* kernel height / width */
    size_t stride_h, stride_w;
    size_t pad_h, pad_w;

    /* Dropout. */
    nn_float drop_p;
    uint8_t *drop_mask;         /* [out_size], allocated for dropout layers */

    /* Embedding. */
    size_t vocab_size;
    size_t embed_dim;
} nn_layer;

/* ===================== Network ===================== */
typedef struct {
    nn_shape input_shape;
    size_t input_size;
    size_t output_size;

    size_t n_layers;
    size_t cap_layers;
    nn_layer *layers;

    nn_loss loss;
    bool training;          /* controls dropout; set by the training loop */

    /* Input normalization: x_norm[i] = (x[i] - norm_mean[i]) / norm_std[i] */
    nn_float *norm_mean;    /* [input_size] */
    nn_float *norm_std;     /* [input_size] */

    /* Target normalization: y_norm[k] = (y[k] - norm_y_mean[k]) / norm_y_std[k] */
    nn_float *norm_y_mean;  /* [output_size] */
    nn_float *norm_y_std;   /* [output_size] */

    /* Optimizer bookkeeping. */
    nn_optimizer opt;
    size_t adam_t;
    bool has_grads;
    bool has_opt_state;
} nn_t;

/* ===================== Random seed ===================== */
/**
 * Seed the library RNG used for weight init, shuffling and dropout.
 * seed == 0 seeds from the clock; any other value is fully reproducible.
 * If never called, the library uses a fixed default seed (reproducible runs).
 */
void nn_seed(uint64_t seed);

/* ===================== Construction: builder API ===================== */
/**
 * Start an empty network taking a (c, h, w) input tensor.
 * Use (n, 1, 1) for plain vectors.
 */
nn_t *nn_new(size_t in_c, size_t in_h, size_t in_w);

/** Fully connected layer; flattens its input automatically. */
int nn_add_dense(nn_t *nn, size_t units, nn_activation act);

/** 2D convolution. pad == 0 is "valid"; pad == k/2 keeps the size ("same"). */
int nn_add_conv2d(nn_t *nn, size_t filters,
                  size_t kh, size_t kw,
                  size_t stride_h, size_t stride_w,
                  size_t pad_h, size_t pad_w,
                  nn_activation act);

/** 1D convolution over the width axis (kernel 1 x k); for sequences/NLP. */
int nn_add_conv1d(nn_t *nn, size_t filters, size_t k,
                  size_t stride, size_t pad, nn_activation act);

int nn_add_maxpool2d(nn_t *nn, size_t kh, size_t kw, size_t stride_h, size_t stride_w);
int nn_add_avgpool2d(nn_t *nn, size_t kh, size_t kw, size_t stride_h, size_t stride_w);

/** Pool the whole spatial extent: (C,H,W) -> (C,1,1). */
int nn_add_global_maxpool(nn_t *nn);
int nn_add_global_avgpool(nn_t *nn);

/** Reshape to (N,1,1). Optional: dense layers already flatten. */
int nn_add_flatten(nn_t *nn);

/** Inverted dropout, active only while nn->training is true. */
int nn_add_dropout(nn_t *nn, nn_float p);

/**
 * Embedding lookup. Must be the first layer.
 * Input is a length-seq_len vector of token ids stored as nn_float.
 * Output shape is (embed_dim, 1, seq_len) so nn_add_conv1d() slides over time.
 */
int nn_add_embedding(nn_t *nn, size_t vocab_size, size_t embed_dim);

/** Pick the loss. Defaults to NN_LOSS_MSE. */
void nn_set_loss(nn_t *nn, nn_loss loss);

/* ===================== Construction: legacy MLP API ===================== */
/**
 * Create a fully connected network (unchanged from the MLP-only version).
 *
 * sizes: array of length n_layers+1, sizes[0] = input dim.
 * acts:  array of length n_layers, one activation per layer.
 */
nn_t *nn_create(const size_t *sizes,
                const nn_activation *acts,
                size_t n_layers);

/** Free all memory. */
void nn_free(nn_t *nn);

/* ===================== Inference ===================== */
/** Forward pass; the result stays in the last layer's a[]. */
void nn_forward(nn_t *nn, const nn_float *x);

/** Forward pass + copy the output into out[output_size]. */
void nn_predict(nn_t *nn, const nn_float *x, nn_float *out);

/** argmax over the output vector; handy for classifiers. */
size_t nn_predict_class(nn_t *nn, const nn_float *x);

/* ===================== Training ===================== */
typedef struct {
    size_t epochs;
    size_t batch_size;      /* 1 = online SGD */
    nn_float lr;
    nn_float lr_decay;      /* lr *= lr_decay after every epoch (1.0 = off) */
    nn_float l2;            /* L2 weight decay (0 = off) */
    nn_float grad_clip;     /* clip global gradient L2 norm (0 = off) */

    nn_optimizer opt;
    nn_float momentum;          /* NN_OPT_MOMENTUM */
    nn_float beta1, beta2, eps; /* NN_OPT_ADAM */

    bool shuffle;
    int verbose;            /* 0 silent, 1 per epoch, 2 per epoch + progress */

    /* Optional held-out set, evaluated once per epoch. */
    const nn_float *val_x;
    const nn_float *val_y;
    size_t val_n;

    /*
     * Optional per-sample input transform, applied to TRAINING samples only:
     * validation and nn_evaluate always see the untouched input. dst and src
     * are both input_size floats. Use this for data augmentation; nn_data.h
     * has nn_augment_cb() ready to plug in here.
     */
    void (*augment)(nn_float *dst, const nn_float *src, size_t in_size, void *user);
    void *augment_user;

    /* Optional per-epoch callback. val_loss/val_acc are -1 when no val set. */
    void (*on_epoch)(size_t epoch, nn_float loss, nn_float val_loss,
                     nn_float val_acc, void *user);
    void *user;
} nn_train_cfg;

/** Sensible defaults: 10 epochs, batch 32, Adam, lr 1e-3, shuffle, verbose 1. */
nn_train_cfg nn_train_cfg_default(void);

/**
 * Full training loop. x is [n_samples][input_size], y is [n_samples][output_size]
 * (both row-major, already normalized if you use normalization).
 * Returns the mean training loss of the final epoch.
 */
nn_float nn_fit(nn_t *nn,
                const nn_float *x,
                const nn_float *y,
                size_t n_samples,
                const nn_train_cfg *cfg);

/** Mean loss over a dataset (no parameter updates). */
nn_float nn_evaluate(nn_t *nn, const nn_float *x, const nn_float *y, size_t n_samples);

/** Classification accuracy in [0,1]: argmax(pred) vs argmax(target). */
nn_float nn_accuracy(nn_t *nn, const nn_float *x, const nn_float *y, size_t n_samples);

/** Online SGD on one sample (no gradient buffers are allocated). */
void nn_train_sample(nn_t *nn,
                     const nn_float *x,
                     const nn_float *y,
                     nn_float learning_rate);

/**
 * Forward + backward for one sample, accumulating dL/dW and dL/db into each
 * layer's dW[] / db[] (allocated on first use). No parameters are changed, so
 * this is the hook for custom optimizers and for gradient checking.
 * Pass zero_first = true to clear the accumulators before the pass.
 * Honours nn->training, so set it to false to bypass dropout.
 * Returns 0 on success.
 */
int nn_compute_gradients(nn_t *nn, const nn_float *x, const nn_float *y, bool zero_first);

/** Legacy loop: online SGD, MSE, no shuffling; prints the loss per epoch. */
void nn_train(nn_t *nn,
              const nn_float *x,
              const nn_float *y,
              size_t n_samples,
              size_t n_epochs,
              nn_float learning_rate);

/* ===================== Introspection ===================== */
/** Total trainable parameters. */
size_t nn_num_params(const nn_t *nn);

/** Bytes currently allocated by the network (weights + caches + optimizer state). */
size_t nn_memory_bytes(const nn_t *nn);

/** Print a layer table to stdout. */
void nn_summary(const nn_t *nn);

/** Release gradient accumulators and optimizer state (keeps the weights). */
void nn_free_training_state(nn_t *nn);

/* ===================== Input normalization ===================== */
void nn_normalize_fit(nn_t *nn, const nn_float *x, size_t n_samples);
void nn_normalize_apply(nn_t *nn, nn_float *x_norm, const nn_float *x);
void nn_normalize_dataset(nn_t *nn, nn_float *x, size_t n_samples);

/* ===================== Target normalization ===================== */
void nn_target_normalize_fit(nn_t *nn, const nn_float *y, size_t n_samples);
void nn_target_normalize_dataset(nn_t *nn, nn_float *y, size_t n_samples);
void nn_target_denormalize(nn_t *nn, nn_float *y_denorm, const nn_float *y_norm);

/* ===================== Save / load ===================== */
/**
 * Write architecture, activations, weights, biases and normalization stats.
 * Format "BNN3" (supports every layer type). Returns 0 on success.
 */
int nn_save_model(const nn_t *nn, const char *path);

/** Load a model. Reads both "BNN3" and the legacy dense-only "BNN2" files. */
nn_t *nn_load_model(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* NN_H */
