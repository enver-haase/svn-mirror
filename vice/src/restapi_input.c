/** \file   restapi_input.c
 *  \brief  REST API machine:input: press keys and move joysticks
 *
 *  \author Enver Haase <enver.haase@infraleap.com>
 *
 *  Follows firmware 1.2.1 of the C64 Ultimate; the rules and the wording of the
 *  errors are those of software/api/input_api.h and route_input.cc in
 *  GideonZ/1541ultimate. Mouse events are not implemented.
 */

/*
 * This file is part of VICE, the Versatile Commodore Emulator.
 * See README for copyright notice.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA
 *  02111-1307  USA.
 *
 */

#include "vice.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "joyport.h"
#include "joystick.h"
#include "keyboard.h"
#include "lib.h"
#include "maincpu.h"
#include "restapi_http.h"
#include "restapi_input.h"
#include "util.h"

#define MAX_BODY        4096
#define MAX_JSON_VALUES 1024
#define MAX_JSON_DEPTH  16
#define MAX_EVENTS      64
#define MAX_KEYS        8
#define MAX_DIRECTIONS  7

/* a tap holds its keys down for this many frames, and the next one waits for
   this many after the release: the KERNAL scans the keyboard once per frame */
#define KEY_TAP_FRAMES  2
#define KEY_GAP_FRAMES  1
#define JOY_TAP_FRAMES  1

/* Taps waiting for their turn. The device makes the request wait while its
   queue is full; here that would stop the emulation that empties it. */
#define MAX_TAPS        1024

/* ------------------------------------------------------------------------- */
/* JSON                                                                      */

typedef enum json_type_e {
    JSON_OBJECT,
    JSON_LIST,
    JSON_STRING,
    JSON_INTEGER,
    JSON_OTHER      /* true, false, null and fractions */
} json_type_t;

typedef struct json_s {
    json_type_t type;
    char *key;              /* member name inside an object, else NULL */
    char *string;
    long integer;
    int count;              /* elements of an object or a list */
    struct json_s *first;
    struct json_s *next;
} json_t;

/* the firmware's error codes, which its message shows */
#define JSON_ERROR_INVALID  (-2)
#define JSON_ERROR_PARTIAL  (-3)
#define JSON_ERROR_VALUES   (-100)

typedef struct json_parser_s {
    const char *pos;
    int values;
    int error;
} json_parser_t;

static void json_free(json_t *json)
{
    while (json != NULL) {
        json_t *next = json->next;

        json_free(json->first);
        lib_free(json->key);
        lib_free(json->string);
        lib_free(json);
        json = next;
    }
}

static void json_skip_space(json_parser_t *parser)
{
    while (*parser->pos == ' ' || *parser->pos == '\t'
           || *parser->pos == '\r' || *parser->pos == '\n') {
        parser->pos++;
    }
}

static int json_fail(json_parser_t *parser)
{
    if (parser->error == 0) {
        parser->error = (*parser->pos == '\0') ? JSON_ERROR_PARTIAL : JSON_ERROR_INVALID;
    }
    return -1;
}

/** \brief  Count one more value, which the firmware's tokenizer limits */
static int json_count(json_parser_t *parser)
{
    if (++parser->values > MAX_JSON_VALUES) {
        parser->error = JSON_ERROR_VALUES;
        return -1;
    }
    return 0;
}

/** \brief  Read the string at the opening quote
 *
 * \return  the string, or NULL on error
 */
static char *json_read_string(json_parser_t *parser)
{
    char *text = lib_malloc(strlen(parser->pos) + 1);
    size_t length = 0;

    parser->pos++;
    while (*parser->pos != '"') {
        char c = *parser->pos;

        if (c == '\\') {
            parser->pos++;
            c = *parser->pos;
            switch (c) {
                case '"':
                case '\\':
                case '/':
                    break;
                case 'b':
                    c = '\b';
                    break;
                case 'f':
                    c = '\f';
                    break;
                case 'n':
                    c = '\n';
                    break;
                case 'r':
                    c = '\r';
                    break;
                case 't':
                    c = '\t';
                    break;
                case 'u': {
                    /* no name in this API needs one; keep its place */
                    int i;

                    for (i = 0; i < 4; i++) {
                        if (!isxdigit((unsigned char)parser->pos[1])) {
                            parser->pos++;
                            lib_free(text);
                            json_fail(parser);
                            return NULL;
                        }
                        parser->pos++;
                    }
                    c = '?';
                    break;
                }
                default:
                    c = '\0';
                    break;
            }
        }
        if (c == '\0') {
            lib_free(text);
            json_fail(parser);
            return NULL;
        }
        text[length++] = c;
        parser->pos++;
    }
    parser->pos++;
    text[length] = '\0';
    return text;
}

static json_t *json_read_value(json_parser_t *parser, int depth);

/** \brief  Read the elements of the object or list at the opening bracket */
static int json_read_elements(json_parser_t *parser, json_t *json, char close, int depth)
{
    json_t **tail = &json->first;

    parser->pos++;
    json_skip_space(parser);
    if (*parser->pos == close) {
        parser->pos++;
        return 0;
    }
    for (;;) {
        char *key = NULL;

        json_skip_space(parser);
        if (json->type == JSON_OBJECT) {
            if (*parser->pos != '"') {
                return json_fail(parser);
            }
            if (json_count(parser) < 0) {
                return -1;
            }
            key = json_read_string(parser);
            if (key == NULL) {
                return -1;
            }
            json_skip_space(parser);
            if (*parser->pos != ':') {
                lib_free(key);
                return json_fail(parser);
            }
            parser->pos++;
        }
        *tail = json_read_value(parser, depth + 1);
        if (*tail == NULL) {
            lib_free(key);
            return -1;
        }
        (*tail)->key = key;
        tail = &(*tail)->next;
        json->count++;

        json_skip_space(parser);
        if (*parser->pos == close) {
            parser->pos++;
            return 0;
        }
        if (*parser->pos != ',') {
            return json_fail(parser);
        }
        parser->pos++;
    }
}

/** \brief  Read a number, true, false or null */
static int json_read_primitive(json_parser_t *parser, json_t *json)
{
    static const char * const words[] = { "true", "false", "null" };
    char *end;
    size_t i;

    json->type = JSON_OTHER;
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strncmp(parser->pos, words[i], strlen(words[i])) == 0) {
            parser->pos += strlen(words[i]);
            return 0;
        }
    }
    if (*parser->pos != '-' && !isdigit((unsigned char)*parser->pos)) {
        return json_fail(parser);
    }
    json->integer = strtol(parser->pos, &end, 10);
    if (end == parser->pos) {
        return json_fail(parser);
    }
    if (*end == '.' || *end == 'e' || *end == 'E') {
        strtod(parser->pos, &end);
    } else {
        json->type = JSON_INTEGER;
    }
    parser->pos = end;
    return 0;
}

/** \brief  Read one value and everything in it
 *
 * \return  the value, or NULL on error
 */
static json_t *json_read_value(json_parser_t *parser, int depth)
{
    json_t *json;
    int result = 0;

    json_skip_space(parser);
    if (depth > MAX_JSON_DEPTH) {
        json_fail(parser);
        return NULL;
    }
    if (json_count(parser) < 0) {
        return NULL;
    }
    json = lib_calloc(1, sizeof(json_t));
    switch (*parser->pos) {
        case '{':
            json->type = JSON_OBJECT;
            result = json_read_elements(parser, json, '}', depth);
            break;
        case '[':
            json->type = JSON_LIST;
            result = json_read_elements(parser, json, ']', depth);
            break;
        case '"':
            json->type = JSON_STRING;
            json->string = json_read_string(parser);
            result = (json->string == NULL) ? -1 : 0;
            break;
        default:
            result = json_read_primitive(parser, json);
            break;
    }
    if (result < 0) {
        json_free(json);
        return NULL;
    }
    return json;
}

/** \brief  Parse \a text
 *
 * \param[out]  error   why it failed
 *
 * \return  the root value, or NULL on error
 */
static json_t *json_parse(const char *text, int *error)
{
    json_parser_t parser;
    json_t *json;

    parser.pos = text;
    parser.values = 0;
    parser.error = 0;
    json = json_read_value(&parser, 0);
    if (json != NULL) {
        json_skip_space(&parser);
        if (*parser.pos != '\0') {
            json_free(json);
            json = NULL;
            json_fail(&parser);
        }
    }
    *error = parser.error;
    return json;
}

static const json_t *json_get(const json_t *object, const char *key)
{
    const json_t *member;

    for (member = object->first; member != NULL; member = member->next) {
        if (strcmp(member->key, key) == 0) {
            return member;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* events                                                                    */

typedef enum event_kind_e {
    EVENT_KEYS,
    EVENT_JOYSTICK,
    EVENT_RELEASE_ALL,
    EVENT_MOUSE
} event_kind_t;

typedef enum transition_e {
    TRANSITION_PRESS,
    TRANSITION_RELEASE,
    TRANSITION_TAP
} transition_t;

/** \brief  A set of keys, one bit per matrix position, and RESTORE */
typedef struct keys_s {
    uint8_t matrix[8];
    int restore;
} keys_t;

typedef struct input_event_s {
    event_kind_t kind;
    transition_t transition;
    keys_t keys;
    int port;               /* 0 or 1 */
    unsigned int directions;
} input_event_t;

/** \brief  The keys, in the order of the C64 keyboard matrix */
static const char * const key_names[8][8] = {
    { "inst_del", "return", "cursor_left_right", "f7", "f1", "f3", "f5", "cursor_up_down" },
    { "3", "w", "a", "4", "z", "s", "e", "left_shift" },
    { "5", "r", "d", "6", "c", "f", "t", "x" },
    { "7", "y", "g", "8", "b", "h", "u", "v" },
    { "9", "i", "j", "0", "m", "k", "o", "n" },
    { "plus", "p", "l", "minus", "period", "colon", "at", "comma" },
    { "pound", "star", "semicolon", "clr_home", "right_shift", "equals", "arrow_up", "slash" },
    { "1", "arrow_left", "ctrl", "2", "space", "commodore", "q", "run_stop" }
};

/** \brief  Joystick inputs; the index is the bit, here as in joyport.h */
static const char * const direction_names[MAX_DIRECTIONS] = {
    "up", "down", "left", "right", "fire", "fire2", "fire3"
};

/** \brief  \a name as an error message quotes it, cut to 31 characters */
static const char *preview(const char *name)
{
    static char text[32];

    if (strlen(name) < sizeof(text)) {
        strcpy(text, name);
    } else {
        memcpy(text, name, sizeof(text) - 4);
        strcpy(text + sizeof(text) - 4, "...");
    }
    return text;
}

/** \brief  Set \a error, which the caller frees, and fail */
static int event_error(char **error, char *text)
{
    *error = text;
    return -1;
}

/** \brief  Refuse members of \a object that \a allowed does not list */
static int check_members(const json_t *object, const char * const *allowed, char **error)
{
    const json_t *member;

    for (member = object->first; member != NULL; member = member->next) {
        int i = 0;

        while (allowed[i] != NULL && strcmp(allowed[i], member->key) != 0) {
            i++;
        }
        if (allowed[i] == NULL) {
            return event_error(error, lib_msprintf("Unknown field `%s`.",
                                                   preview(member->key)));
        }
    }
    return 0;
}

/** \brief  Get the string member \a name, which must be there */
static const char *string_member(const json_t *object, const char *name, char **error)
{
    const json_t *member = json_get(object, name);

    if (member == NULL) {
        event_error(error, lib_msprintf("`%s` is required.", name));
        return NULL;
    }
    if (member->type != JSON_STRING) {
        event_error(error, lib_msprintf("`%s` must be a string.", name));
        return NULL;
    }
    return member->string;
}

static int parse_transition(const json_t *object, input_event_t *event, char **error)
{
    const char *name = string_member(object, "transition", error);

    if (name == NULL) {
        return -1;
    }
    if (strcmp(name, "press") == 0) {
        event->transition = TRANSITION_PRESS;
    } else if (strcmp(name, "release") == 0) {
        event->transition = TRANSITION_RELEASE;
    } else if (strcmp(name, "tap") == 0) {
        event->transition = TRANSITION_TAP;
    } else {
        return event_error(error, lib_strdup("`transition` must be one of "
                                             "`press`, `release`, or `tap`."));
    }
    return 0;
}

/** \brief  Get the list member `inputs`, which must hold 1..\a max entries */
static const json_t *inputs_member(const json_t *object, int max, char **error)
{
    const json_t *inputs = json_get(object, "inputs");

    if (inputs == NULL) {
        event_error(error, lib_strdup("`inputs` is required."));
        return NULL;
    }
    if (inputs->type != JSON_LIST) {
        event_error(error, lib_strdup("`inputs` must be an array."));
        return NULL;
    }
    if (inputs->count < 1 || inputs->count > max) {
        event_error(error, lib_msprintf("`inputs` must contain 1..%d entries.", max));
        return NULL;
    }
    return inputs;
}

/** \brief  Add the key called \a name to \a keys
 *
 * \return  0, or -1 if there is no such key, or 1 if it was there already
 */
static int add_key(keys_t *keys, const char *name)
{
    int row, col;

    if (strcmp(name, "restore") == 0) {
        if (keys->restore) {
            return 1;
        }
        keys->restore = 1;
        return 0;
    }
    for (row = 0; row < 8; row++) {
        for (col = 0; col < 8; col++) {
            if (strcmp(name, key_names[row][col]) == 0) {
                if (keys->matrix[row] & (1 << col)) {
                    return 1;
                }
                keys->matrix[row] |= 1 << col;
                return 0;
            }
        }
    }
    return -1;
}

static int add_direction(unsigned int *directions, const char *name)
{
    int i;

    for (i = 0; i < MAX_DIRECTIONS; i++) {
        if (strcmp(name, direction_names[i]) == 0) {
            if (*directions & (1U << i)) {
                return 1;
            }
            *directions |= 1U << i;
            return 0;
        }
    }
    return -1;
}

/** \brief  Read the names in `inputs` into \a event */
static int parse_inputs(const json_t *inputs, input_event_t *event, char **error)
{
    int keyboard = event->kind == EVENT_KEYS;
    const json_t *entry;

    for (entry = inputs->first; entry != NULL; entry = entry->next) {
        int result;

        if (entry->type != JSON_STRING) {
            return event_error(error, lib_msprintf("%s inputs must be strings.",
                                                   keyboard ? "Keyboard" : "Joystick"));
        }
        result = keyboard ? add_key(&event->keys, entry->string)
                          : add_direction(&event->directions, entry->string);
        if (result < 0) {
            return event_error(error, lib_msprintf("`%s` is not a valid %s input.",
                                                   preview(entry->string),
                                                   keyboard ? "keyboard" : "joystick"));
        }
        if (result > 0) {
            return event_error(error, lib_msprintf("`%s` appears more than once in `inputs`.",
                                                   preview(entry->string)));
        }
    }
    return 0;
}

static int parse_keyboard_event(const json_t *object, input_event_t *event, char **error)
{
    static const char * const allowed[] = { "kind", "inputs", "transition", NULL };
    const json_t *inputs;

    event->kind = EVENT_KEYS;
    if (check_members(object, allowed, error) < 0
        || parse_transition(object, event, error) < 0) {
        return -1;
    }
    inputs = inputs_member(object, MAX_KEYS, error);
    if (inputs == NULL || parse_inputs(inputs, event, error) < 0) {
        return -1;
    }
    /* RESTORE is an edge on the NMI line, so there is nothing to hold */
    if (event->keys.restore && event->transition != TRANSITION_TAP) {
        return event_error(error, lib_strdup("`restore` is only valid with transition `tap`."));
    }
    return 0;
}

static int parse_joystick_event(const json_t *object, input_event_t *event, char **error)
{
    static const char * const allowed[] = { "kind", "port", "inputs", "transition", NULL };
    const json_t *port;
    const json_t *inputs;

    event->kind = EVENT_JOYSTICK;
    if (check_members(object, allowed, error) < 0
        || parse_transition(object, event, error) < 0) {
        return -1;
    }
    port = json_get(object, "port");
    if (port == NULL) {
        return event_error(error, lib_strdup("`port` is required."));
    }
    if (port->type != JSON_INTEGER) {
        return event_error(error, lib_strdup("`port` must be an integer."));
    }
    if (port->integer != 1 && port->integer != 2) {
        return event_error(error, lib_strdup("`port` must be 1 or 2."));
    }
    event->port = (int)port->integer - 1;

    inputs = inputs_member(object, MAX_DIRECTIONS, error);
    if (inputs == NULL) {
        return -1;
    }
    return parse_inputs(inputs, event, error);
}

static int parse_event(const json_t *json, input_event_t *event, char **error)
{
    static const char * const release_all[] = { "kind", NULL };
    const char *kind;

    memset(event, 0, sizeof(*event));
    if (json->type != JSON_OBJECT) {
        return event_error(error, lib_strdup("Each event must be an object."));
    }
    kind = string_member(json, "kind", error);
    if (kind == NULL) {
        return -1;
    }
    if (strcmp(kind, "keyboard") == 0) {
        return parse_keyboard_event(json, event, error);
    }
    if (strcmp(kind, "joystick") == 0) {
        return parse_joystick_event(json, event, error);
    }
    if (strcmp(kind, "mouse") == 0) {
        event->kind = EVENT_MOUSE;
        return 0;
    }
    if (strcmp(kind, "release_all") == 0) {
        event->kind = EVENT_RELEASE_ALL;
        return check_members(json, release_all, error);
    }
    return event_error(error, lib_strdup("`kind` must be one of `keyboard`, `joystick`, "
                                         "`mouse`, or `release_all`."));
}

/** \brief  Check a whole batch
 *
 * \param[out]  index   event the error is about, or -1
 *
 * \return  number of events, or -1 on error
 */
static int parse_batch(const json_t *root, input_event_t *events, int *index, char **error)
{
    static const char * const allowed[] = { "events", NULL };
    const json_t *list;
    const json_t *entry;
    int i = 0;

    *index = -1;
    if (root->type != JSON_OBJECT) {
        return event_error(error, lib_strdup("Root must be an object."));
    }
    if (check_members(root, allowed, error) < 0) {
        return -1;
    }
    list = json_get(root, "events");
    if (list == NULL) {
        return event_error(error, lib_strdup("`events` is required."));
    }
    if (list->type != JSON_LIST) {
        return event_error(error, lib_strdup("`events` must be an array."));
    }
    if (list->count < 1 || list->count > MAX_EVENTS) {
        return event_error(error, lib_msprintf("`events` must contain 1..%d entries.",
                                               MAX_EVENTS));
    }
    for (entry = list->first; entry != NULL; entry = entry->next, i++) {
        if (parse_event(entry, &events[i], error) < 0) {
            *index = i;
            return -1;
        }
    }
    return list->count;
}

/* ------------------------------------------------------------------------- */
/* state                                                                     */

/** \brief  Keys held by `press`, and keys held by the running tap */
static keys_t held_keys;
static keys_t tapped_keys;
static int tap_frames = 0;      /* frames the running tap has left */
static int gap_frames = 0;      /* frames to wait before the next one */

/** \brief  Keys handed to the emulated keyboard, so that keys the monitor
 *          presses are left alone */
static keys_t applied_keys;

/** \brief  Taps waiting for their turn, a ring buffer */
static keys_t taps[MAX_TAPS];
static int tap_first = 0;
static int tap_count = 0;

static unsigned int held_directions[2];
static unsigned int tapped_directions[2];
static int direction_frames[2][MAX_DIRECTIONS];
static unsigned int applied_directions[2];

static void apply_keys(void)
{
    int row, col;
    int restore = held_keys.restore || tapped_keys.restore;

    for (row = 0; row < 8; row++) {
        uint8_t wanted = held_keys.matrix[row] | tapped_keys.matrix[row];
        uint8_t changed = wanted ^ applied_keys.matrix[row];

        for (col = 0; col < 8; col++) {
            if (changed & (1 << col)) {
                keyboard_inject_key(row, col, (wanted >> col) & 1);
            }
        }
        applied_keys.matrix[row] = wanted;
    }
    /* after the matrix, as RUN/STOP + RESTORE needs it */
    if (restore != applied_keys.restore) {
        keyboard_inject_restore(restore);
        applied_keys.restore = restore;
    }
}

static void apply_directions(int port)
{
    unsigned int wanted = held_directions[port] | tapped_directions[port];

    if (wanted != applied_directions[port]) {
        unsigned int other = joystick_inject_get((unsigned int)port) & ~applied_directions[port];

        joystick_inject_set((unsigned int)port, (uint16_t)(other | wanted));
        applied_directions[port] = wanted;
    }
}

void restapi_input_release_all(void)
{
    memset(&held_keys, 0, sizeof(held_keys));
    memset(&tapped_keys, 0, sizeof(tapped_keys));
    tap_frames = 0;
    gap_frames = 0;
    tap_count = 0;
    memset(held_directions, 0, sizeof(held_directions));
    memset(tapped_directions, 0, sizeof(tapped_directions));
    memset(direction_frames, 0, sizeof(direction_frames));

    apply_keys();
    apply_directions(JOYPORT_1);
    apply_directions(JOYPORT_2);
}

void restapi_input_poll(void)
{
    static CLOCK last_clk = 0;
    int port, i;

    /* also called while the emulation is paused, when no frame has passed */
    if (maincpu_clk == last_clk) {
        return;
    }
    last_clk = maincpu_clk;

    for (port = 0; port < 2; port++) {
        for (i = 0; i < MAX_DIRECTIONS; i++) {
            if (direction_frames[port][i] > 0 && --direction_frames[port][i] == 0) {
                tapped_directions[port] &= ~(1U << i);
            }
        }
        apply_directions(port);
    }

    if (tap_frames > 0) {
        if (--tap_frames == 0) {
            memset(&tapped_keys, 0, sizeof(tapped_keys));
            gap_frames = KEY_GAP_FRAMES - 1;
        }
    } else if (gap_frames > 0) {
        gap_frames--;
    } else if (tap_count > 0) {
        tapped_keys = taps[tap_first];
        tap_first = (tap_first + 1) % MAX_TAPS;
        tap_count--;
        tap_frames = KEY_TAP_FRAMES;
    }
    apply_keys();
}

static void apply_keyboard_event(const input_event_t *event, keys_t *answered)
{
    int row;

    if (event->transition == TRANSITION_TAP) {
        taps[(tap_first + tap_count) % MAX_TAPS] = event->keys;
        tap_count++;
        answered->restore |= event->keys.restore;
    }
    for (row = 0; row < 8; row++) {
        uint8_t keys = event->keys.matrix[row];

        switch (event->transition) {
            case TRANSITION_PRESS:
                held_keys.matrix[row] |= keys;
                break;
            case TRANSITION_RELEASE:
                held_keys.matrix[row] &= ~keys;
                break;
            case TRANSITION_TAP:
                answered->matrix[row] |= keys;
                break;
        }
    }
    apply_keys();
}

static void apply_joystick_event(const input_event_t *event)
{
    int port = event->port;
    int i;

    if (event->transition == TRANSITION_PRESS) {
        held_directions[port] |= event->directions;
    } else {
        if (event->transition == TRANSITION_RELEASE) {
            held_directions[port] &= ~event->directions;
            tapped_directions[port] &= ~event->directions;
        } else {
            tapped_directions[port] |= event->directions;
        }
        for (i = 0; i < MAX_DIRECTIONS; i++) {
            if (event->directions & (1U << i)) {
                direction_frames[port][i] = (event->transition == TRANSITION_TAP) ? JOY_TAP_FRAMES : 0;
            }
        }
    }
    apply_directions(port);
}

/* ------------------------------------------------------------------------- */
/* answer                                                                    */

/** \brief  Append \a name to the JSON strings in \a list */
static char *append_name(char *list, const char *name)
{
    char *longer = lib_msprintf("%s%s\"%s\"", list, (*list != '\0') ? "," : "", name);

    lib_free(list);
    return longer;
}

/** \brief  Answer with what the API holds
 *
 * \param   answered    keys to list although their taps are still to come
 */
static void add_state(restapi_response_t *resp, const keys_t *answered)
{
    char *names = lib_strdup("");
    char *ports[2];
    char *json;
    int row, col, port, i;

    for (row = 0; row < 8; row++) {
        uint8_t keys = held_keys.matrix[row] | tapped_keys.matrix[row] | answered->matrix[row];

        for (col = 0; col < 8; col++) {
            if (keys & (1 << col)) {
                names = append_name(names, key_names[row][col]);
            }
        }
    }
    if (held_keys.restore || tapped_keys.restore || answered->restore) {
        names = append_name(names, "restore");
    }
    json = lib_msprintf("{\"inputs\":[%s]}", names);
    restapi_add_raw(resp, "keyboard", json);
    lib_free(json);
    lib_free(names);

    for (port = 0; port < 2; port++) {
        unsigned int directions = held_directions[port] | tapped_directions[port];

        ports[port] = lib_strdup("");
        for (i = 0; i < MAX_DIRECTIONS; i++) {
            if (directions & (1U << i)) {
                ports[port] = append_name(ports[port], direction_names[i]);
            }
        }
    }
    json = lib_msprintf("[{\"port\":1,\"inputs\":[%s]},{\"port\":2,\"inputs\":[%s]}]",
                        ports[0], ports[1]);
    restapi_add_raw(resp, "joysticks", json);
    lib_free(json);
    lib_free(ports[0]);
    lib_free(ports[1]);

    restapi_add_raw(resp, "mouse", "{\"attached\":false,\"inputs\":[],\"pending\":0}");
}

void restapi_input_get(restapi_request_t *req, restapi_response_t *resp)
{
    keys_t answered;

    memset(&answered, 0, sizeof(answered));
    add_state(resp, &answered);
}

/** \brief  Parse the JSON in the body of \a req, or answer with an error */
static json_t *request_json(restapi_request_t *req, restapi_response_t *resp)
{
    json_t *json;
    char *text;
    int error;

    resp->status = RESTAPI_HTTP_BAD_REQUEST;
    if (req->content_type == NULL
        || util_strcasecmp(req->content_type, "application/json") != 0) {
        restapi_error(resp, "Content type should be 'application/json'.");
        return NULL;
    }
    if (req->body == NULL || req->body_length == 0) {
        restapi_error(resp, "Request body is required.");
        return NULL;
    }
    if (req->body_length > MAX_BODY) {
        restapi_error(resp, "JSON body is too large.");
        return NULL;
    }
    text = lib_malloc(req->body_length + 1);
    memcpy(text, req->body, req->body_length);
    text[req->body_length] = '\0';
    json = json_parse(text, &error);
    lib_free(text);

    if (json == NULL) {
        if (error == JSON_ERROR_VALUES) {
            restapi_error(resp, "The request has more than %d JSON values; "
                          "send long mouse paths in several requests.", MAX_JSON_VALUES);
        } else {
            restapi_error(resp, "JSON could not be parsed. Error: %d", error);
        }
        return NULL;
    }
    resp->status = RESTAPI_HTTP_OK;
    return json;
}

void restapi_input_post(restapi_request_t *req, restapi_response_t *resp)
{
    input_event_t events[MAX_EVENTS];
    json_t *json = request_json(req, resp);
    char *error = NULL;
    keys_t answered;
    int new_taps = 0;
    int count, index, i;

    if (json == NULL) {
        return;
    }
    count = parse_batch(json, events, &index, &error);
    json_free(json);
    if (count < 0) {
        resp->status = RESTAPI_HTTP_BAD_REQUEST;
        if (index >= 0) {
            restapi_error(resp, "events[%d]: %s", index, error);
        } else {
            restapi_error(resp, "%s", error);
        }
        lib_free(error);
        return;
    }

    /* a batch that cannot be applied as a whole changes nothing */
    for (i = 0; i < count; i++) {
        if (events[i].kind == EVENT_MOUSE) {
            resp->status = RESTAPI_HTTP_NOT_IMPLEMENTED;
            restapi_error(resp, "events[%d]: Mouse events are not implemented.", i);
            return;
        }
        if (events[i].kind == EVENT_KEYS && events[i].transition == TRANSITION_TAP) {
            new_taps++;
        }
    }
    if (tap_count + new_taps > MAX_TAPS) {
        resp->status = RESTAPI_HTTP_TOO_MANY_REQUESTS;
        restapi_error(resp, "The batch needs %d key taps and the queue has room for %d.",
                      new_taps, MAX_TAPS - tap_count);
        return;
    }

    memset(&answered, 0, sizeof(answered));
    for (i = 0; i < count; i++) {
        switch (events[i].kind) {
            case EVENT_KEYS:
                apply_keyboard_event(&events[i], &answered);
                break;
            case EVENT_JOYSTICK:
                apply_joystick_event(&events[i]);
                break;
            case EVENT_RELEASE_ALL:
                restapi_input_release_all();
                memset(&answered, 0, sizeof(answered));
                break;
            case EVENT_MOUSE:
                break;
        }
    }
    add_state(resp, &answered);
}
