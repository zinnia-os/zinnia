// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/initgraph.h>
#include <core/tailq.h>
#include <core/types.h>
#include <dev/char/chardev.h>
#include <fs/poll.h>
#include <sync/mutex.h>
#include <stdint.h>
#include <zinnia/input.h>

enum input_ev_type : uint16_t;

enum input_syn : uint16_t;

enum input_code : uint16_t;

enum input_rel : uint16_t;

enum input_abs : uint16_t;

enum input_bus : uint16_t;

struct evdev_reader;

struct input_dev {
    struct chardev dev;
    const char* name;
    struct input_id id;
    uint32_t index;

    uint32_t ev_bits;
    uint8_t key_bits[KEY_CNT / 8];
    uint8_t rel_bits[REL_CNT / 8];
    uint8_t abs_bits[ABS_CNT / 8];
    struct input_absinfo absinfo[ABS_CNT];

    mutex_t lock;
    tailq_head(struct evdev_reader) readers;
    struct poll_event read_event;
};

void input_dev_init(struct input_dev* dev, const char* name, const struct input_id* id);
void input_set_capability(struct input_dev* dev, enum input_ev_type type, uint16_t code);
errno_t input_dev_register(struct input_dev* dev);
void input_report(struct input_dev* dev, enum input_ev_type type, uint16_t code, int32_t value);

void input_keymap_event(enum input_ev_type type, uint16_t code, int32_t value);

INIT_EXTERN(input_stage);
