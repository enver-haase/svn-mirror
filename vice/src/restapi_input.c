/** \file   restapi_input.c
 *  \brief  REST API machine:input: press keys and move joysticks
 *
 *  \author Enver Haase <enver.haase@infraleap.com>
 *
 *  Follows firmware 1.2.1 of the C64 Ultimate; the rules and the wording of the
 *  errors are those of software/api/input_api.h and route_input.cc in
 *  GideonZ/1541ultimate. The mouse behaves as with the device's default settings.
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
#include "machine.h"
#include "maincpu.h"
#include "restapi_http.h"
#include "restapi_input.h"
#include "util.h"

#define MAX_BODY        4096
#define MAX_JSON_VALUES 1024
#define MAX_JSON_DEPTH  31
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

/* The mouse. The device sends its reports at least 20ms apart, here it is one
   per frame. */
#define MAX_MOUSE_REPORTS   1024
#define MAX_MOUSE_MOTION    127     /* counts per axis in one report */
#define MAX_MOUSE_DETENTS   64      /* wheel detents in one event */
#define MAX_PATH_STEPS      256
#define MIN_PATH_INTERVAL   20      /* milliseconds */
#define MAX_PATH_INTERVAL   1000
#define MOUSE_TAP_FRAMES    2
#define MOUSE_MOVE_LIMIT    63      /* counts per axis the device moves for one report */
#define MOUSE_WHEEL_V       20      /* counts the pointer moves for one detent */
#define MOUSE_WHEEL_H       16
/* A driver reads the 7 bit POT values once per frame and takes a larger
   change for one the other way. What waits beyond the second limit is lost. */
#define MOUSE_POT_STEP      63
#define MOUSE_POT_BEHIND    (4 * MOUSE_POT_STEP)

/* ------------------------------------------------------------------------- */
/* JSON                                                                      */

typedef enum json_type_e {
    JSON_OBJECT,
    JSON_LIST,
    JSON_STRING,
    JSON_INTEGER,
    JSON_OTHER      /* true, false, null and any other number */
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
#define JSON_ERROR_VALUES   (-1)

typedef struct json_parser_s {
    const char *pos;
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

/** \brief  Read the four hex digits after the u the parser is at
 *
 * \return  their value, or -1 on error
 */
static long json_read_hex(json_parser_t *parser)
{
    char digits[5] = { 0 };
    int i;

    parser->pos++;
    for (i = 0; i < 4; i++, parser->pos++) {
        if (!isxdigit((unsigned char)*parser->pos)) {
            return -1;
        }
        digits[i] = *parser->pos;
    }
    return strtol(digits, NULL, 16);
}

/** \brief  Read the code of an escape, and of the one after it if they are a pair
 *
 * \return  the code, with '?' for a zero or half a pair, or -1 on error
 */
static long json_read_code(json_parser_t *parser)
{
    long code = json_read_hex(parser);

    if (code >= 0xd800 && code < 0xdc00 && parser->pos[0] == '\\' && parser->pos[1] == 'u') {
        const char *second = parser->pos;
        long low;

        parser->pos++;
        low = json_read_hex(parser);
        if (low < 0) {
            return -1;
        }
        if (low >= 0xdc00 && low < 0xe000) {
            return 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        }
        parser->pos = second;
    }
    return (code == 0 || (code >= 0xd800 && code < 0xe000)) ? '?' : code;
}

/** \brief  Write \a code as UTF-8, which is never longer than its escape
 *
 * \return  number of bytes
 */
static size_t json_put_code(char *text, long code)
{
    if (code < 0x80) {
        text[0] = (char)code;
        return 1;
    }
    if (code < 0x800) {
        text[0] = (char)(0xc0 | (code >> 6));
        text[1] = (char)(0x80 | (code & 0x3f));
        return 2;
    }
    if (code < 0x10000) {
        text[0] = (char)(0xe0 | (code >> 12));
        text[1] = (char)(0x80 | ((code >> 6) & 0x3f));
        text[2] = (char)(0x80 | (code & 0x3f));
        return 3;
    }
    text[0] = (char)(0xf0 | (code >> 18));
    text[1] = (char)(0x80 | ((code >> 12) & 0x3f));
    text[2] = (char)(0x80 | ((code >> 6) & 0x3f));
    text[3] = (char)(0x80 | (code & 0x3f));
    return 4;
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

        if ((unsigned char)c < 0x20) {
            c = '\0';
        } else if (c == '\\') {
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
                    long code = json_read_code(parser);

                    if (code < 0) {
                        lib_free(text);
                        return NULL;
                    }
                    length += json_put_code(text + length, code);
                    continue;
                }
                default:
                    c = '\0';
                    break;
            }
        }
        if (c == '\0') {
            lib_free(text);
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
                return -1;
            }
            key = json_read_string(parser);
            if (key == NULL) {
                return -1;
            }
            json_skip_space(parser);
            if (*parser->pos != ':') {
                lib_free(key);
                return -1;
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
            return -1;
        }
        parser->pos++;
    }
}

/** \brief  Skip the digits at \a pos; there has to be one */
static const char *skip_digits(const char *pos)
{
    if (!isdigit((unsigned char)*pos)) {
        return NULL;
    }
    while (isdigit((unsigned char)*pos)) {
        pos++;
    }
    return pos;
}

/** \brief  Append \a digit to \a value, unless it gets larger than 2^31
 *
 * \return  1 if it fits, else 0
 */
static int add_digit(unsigned long *value, int digit)
{
    if (*value > (0x80000000UL - (unsigned long)digit) / 10) {
        return 0;
    }
    *value = *value * 10 + (unsigned long)digit;
    return 1;
}

/** \brief  Read the number from \a pos to \a end, if its value is an integer of 32 bits
 *
 * \return  1 if it is, else 0
 */
static int exact_integer(const char *pos, const char *end, long *result)
{
    int negative = (*pos == '-');
    int fraction = 0;
    unsigned long value = 0;    /* without the zeros at its end */
    long scale = 0;             /* the power of ten to multiply it with */
    long zeros = 0;

    for (pos += negative; pos < end && *pos != 'e' && *pos != 'E'; pos++) {
        if (*pos == '.') {
            fraction = 1;
            continue;
        }
        scale -= fraction;
        if (*pos == '0') {
            zeros++;
            continue;
        }
        for (; zeros > 0 && value != 0; zeros--) {
            if (!add_digit(&value, 0)) {
                return 0;
            }
        }
        zeros = 0;
        if (!add_digit(&value, *pos - '0')) {
            return 0;
        }
    }
    if (value != 0) {
        scale += zeros;
        if (pos < end) {
            long exponent = strtol(pos + 1, NULL, 10);

            scale += (exponent > 99) ? 99 : (exponent < -9999) ? -9999 : exponent;
        }
        if (scale < 0) {
            return 0;
        }
        for (; scale > 0; scale--) {
            if (!add_digit(&value, 0)) {
                return 0;
            }
        }
    }
    if (value == 0x80000000UL && !negative) {
        return 0;
    }
    *result = negative ? -(long)value : (long)value;
    return 1;
}

/** \brief  Read a number; it is an integer if its value is one of 32 bits,
 *          also when it is written as 1.0 or 1e3
 */
static int json_read_number(json_parser_t *parser, json_t *json)
{
    const char *start = parser->pos;
    const char *pos = start + (*start == '-');
    const char *digits = pos;

    pos = skip_digits(pos);
    if (pos != NULL && *digits == '0' && pos != digits + 1) {
        pos = NULL;
    }
    if (pos != NULL && *pos == '.') {
        pos = skip_digits(pos + 1);
    }
    if (pos != NULL && (*pos == 'e' || *pos == 'E')) {
        pos++;
        pos = skip_digits(pos + (*pos == '+' || *pos == '-'));
    }
    if (pos == NULL) {
        return -1;
    }
    if (exact_integer(start, pos, &json->integer)) {
        json->type = JSON_INTEGER;
    }
    parser->pos = pos;
    return 0;
}

/** \brief  Read a number, true, false or null */
static int json_read_primitive(json_parser_t *parser, json_t *json)
{
    static const char * const words[] = { "true", "false", "null" };
    size_t i;

    json->type = JSON_OTHER;
    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strncmp(parser->pos, words[i], strlen(words[i])) == 0) {
            parser->pos += strlen(words[i]);
            return 0;
        }
    }
    return json_read_number(parser, json);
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
    if (depth >= MAX_JSON_DEPTH && (*parser->pos == '{' || *parser->pos == '[')) {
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

/** \brief  A value or name, for json_tokenize() */
typedef struct json_token_s {
    char type;              /* { [ " or 0 for a number or a word */
    int open;               /* its closing bracket is still to come */
    int size;
    int parent;
} json_token_t;

/** \brief  Go over the string at \a pos
 *
 * \return  position of its closing quote, or an error
 */
static long json_tokenize_string(const char *text, size_t length, size_t pos)
{
    int i;

    for (pos++; pos < length && text[pos] != '\0'; pos++) {
        if (text[pos] == '"') {
            return (long)pos;
        }
        if (text[pos] == '\\' && pos + 1 < length) {
            pos++;
            if (text[pos] == 'u') {
                for (i = 0; i < 4 && pos + 1 < length && text[pos + 1] != '\0'; i++, pos++) {
                    if (!isxdigit((unsigned char)text[pos + 1])) {
                        return JSON_ERROR_INVALID;
                    }
                }
            } else if (text[pos] == '\0' || strchr("\"/\\bfrnt", text[pos]) == NULL) {
                return JSON_ERROR_INVALID;
            }
        }
    }
    return JSON_ERROR_PARTIAL;
}

/** \brief  Find the error the firmware's tokenizer finds in \a text
 *
 * It runs before the grammar is checked, and what it makes of malformed text
 * decides which error the device reports. So this takes the same steps as
 * jsmn (Copyright (c) 2010 Serge Zaitsev, MIT license) does in its strict mode.
 *
 * \return  0, or the error
 */
static int json_tokenize(const char *text, size_t length)
{
    static json_token_t tokens[MAX_JSON_VALUES];
    int count = 0;
    int super = -1;         /* the token that gets the next one */
    int i;
    size_t pos;

    for (pos = 0; pos < length && text[pos] != '\0'; pos++) {
        char c = text[pos];
        char type;

        switch (c) {
            case ' ':
            case '\t':
            case '\r':
            case '\n':
                continue;
            case ':':
                super = count - 1;
                continue;
            case ',':
                if (super >= 0 && tokens[super].type != '{' && tokens[super].type != '[') {
                    super = tokens[super].parent;
                }
                continue;
            case '}':
            case ']':
                type = (c == '}') ? '{' : '[';
                if (count == 0) {
                    return JSON_ERROR_INVALID;
                }
                for (i = count - 1; !tokens[i].open && tokens[i].parent >= 0; ) {
                    i = tokens[i].parent;
                }
                if (tokens[i].type != type) {
                    return JSON_ERROR_INVALID;
                }
                if (tokens[i].open) {
                    tokens[i].open = 0;
                    super = tokens[i].parent;
                } else if (super < 0) {
                    return JSON_ERROR_INVALID;
                }
                continue;
            case '{':
            case '[':
                type = c;
                break;
            case '"': {
                long end = json_tokenize_string(text, length, pos);

                if (end < 0) {
                    return (int)end;
                }
                pos = (size_t)end;
                type = c;
                break;
            }
            default:
                if (c != '-' && c != 't' && c != 'f' && c != 'n' && !isdigit((unsigned char)c)) {
                    return JSON_ERROR_INVALID;
                }
                if (super >= 0 && (tokens[super].type == '{'
                                   || (tokens[super].type == '"' && tokens[super].size != 0))) {
                    return JSON_ERROR_INVALID;
                }
                while (pos < length && text[pos] != '\0'
                       && strchr("\t\r\n ,]}", text[pos]) == NULL) {
                    if ((unsigned char)text[pos] < 32 || (unsigned char)text[pos] >= 127) {
                        return JSON_ERROR_INVALID;
                    }
                    pos++;
                }
                if (pos >= length || text[pos] == '\0') {
                    return JSON_ERROR_PARTIAL;
                }
                pos--;
                type = '0';
                break;
        }

        if (count == MAX_JSON_VALUES) {
            return JSON_ERROR_VALUES;
        }
        if (super >= 0) {
            if (tokens[super].type == '{' && type != '"') {
                return JSON_ERROR_INVALID;
            }
            tokens[super].size++;
        }
        tokens[count].type = type;
        tokens[count].open = (type == '{' || type == '[');
        tokens[count].size = 0;
        tokens[count].parent = super;
        if (tokens[count].open) {
            super = count;
        }
        count++;
    }
    for (i = 0; i < count; i++) {
        if (tokens[i].open) {
            return JSON_ERROR_PARTIAL;
        }
    }
    return 0;
}

/** \brief  Parse \a length characters of \a text, which a NUL follows
 *
 * \param[out]  error   why it failed
 *
 * \return  the root value, or NULL on error
 */
static json_t *json_parse(const char *text, size_t length, int *error)
{
    json_parser_t parser;
    json_t *json;

    *error = json_tokenize(text, length);
    if (*error < 0) {
        return NULL;
    }
    parser.pos = text;
    json = json_read_value(&parser, 0);
    if (json != NULL) {
        json_skip_space(&parser);
        if (parser.pos != text + length) {
            json_free(json);
            json = NULL;
        }
    }
    if (json == NULL) {
        *error = JSON_ERROR_INVALID;
    }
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
    EVENT_MOUSE_BUTTONS,
    EVENT_MOUSE_MOVE,
    EVENT_MOUSE_WHEEL,
    EVENT_MOUSE_PATH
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
    unsigned int buttons;
    int x;                  /* of a move; right and down are positive */
    int y;
    int wheel_v;            /* detents; away from the user and right are positive */
    int wheel_h;
    const json_t *path;     /* its steps, part of the request */
    int interval;           /* milliseconds from one step to the next */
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

#define MOUSE_BUTTONS   3

/** \brief  Mouse buttons; the index is the bit */
static const char * const button_names[MOUSE_BUTTONS] = { "left", "right", "middle" };

/** \brief  Joystick lines the buttons share */
static const unsigned int button_lines[MOUSE_BUTTONS] = { JOYPORT_FIRE, JOYPORT_UP, JOYPORT_DOWN };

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

/** \brief  Get an optional integer member within \a low to \a high
 *
 * \param[in]      prefix  name of the object and a dot, for the error message
 * \param[in,out]  value   keeps its value if there is no such member
 *
 * \return  1 if it is there, 0 if not, or -1 on error
 */
static int int_member(const json_t *object, const char *prefix, const char *name,
                      int low, int high, int *value, char **error)
{
    const json_t *member = json_get(object, name);

    if (member == NULL) {
        return 0;
    }
    if (member->type != JSON_INTEGER) {
        return event_error(error, lib_msprintf("`%s%s` must be an integer.", prefix, name));
    }
    if (member->integer < low || member->integer > high) {
        return event_error(error, lib_msprintf("`%s%s` must be %d..%d.", prefix, name, low, high));
    }
    *value = (int)member->integer;
    return 1;
}

/** \brief  Read two optional integers out of the object member \a name
 *
 * \return  number of them that are there, or -1 on error
 */
static int parse_pair(const json_t *object, const char *name,
                      const char *first, const char *second, int limit,
                      int *first_value, int *second_value, char **error)
{
    const json_t *pair = json_get(object, name);
    const json_t *member;
    char *prefix;
    int found, more;

    if (pair->type != JSON_OBJECT) {
        return event_error(error, lib_msprintf("`%s` must be an object.", name));
    }
    for (member = pair->first; member != NULL; member = member->next) {
        if (strcmp(member->key, first) != 0 && strcmp(member->key, second) != 0) {
            return event_error(error, lib_msprintf("Unknown field `%s.%s`.", name,
                                                   preview(member->key)));
        }
    }
    prefix = lib_msprintf("%s.", name);
    found = int_member(pair, prefix, first, -limit, limit, first_value, error);
    if (found >= 0) {
        more = int_member(pair, prefix, second, -limit, limit, second_value, error);
        found = (more < 0) ? -1 : found + more;
    }
    lib_free(prefix);
    return found;
}

static int parse_mouse_buttons(const json_t *object, input_event_t *event, char **error)
{
    const json_t *inputs;
    const json_t *entry;

    event->kind = EVENT_MOUSE_BUTTONS;
    if (parse_transition(object, event, error) < 0) {
        return -1;
    }
    inputs = inputs_member(object, MOUSE_BUTTONS, error);
    if (inputs == NULL) {
        return -1;
    }
    for (entry = inputs->first; entry != NULL; entry = entry->next) {
        int i = 0;

        if (entry->type != JSON_STRING) {
            return event_error(error, lib_strdup("Mouse inputs must be strings."));
        }
        while (i < MOUSE_BUTTONS && strcmp(entry->string, button_names[i]) != 0) {
            i++;
        }
        if (i == MOUSE_BUTTONS) {
            return event_error(error, lib_msprintf("`%s` is not a valid mouse input.",
                                                   preview(entry->string)));
        }
        if (event->buttons & (1U << i)) {
            return event_error(error, lib_msprintf("`%s` appears more than once in `inputs`.",
                                                   preview(entry->string)));
        }
        event->buttons |= 1U << i;
    }
    return 0;
}

static int parse_mouse_path(const json_t *object, input_event_t *event, char **error)
{
    const json_t *path = json_get(object, "path");
    const json_t *step;
    int i = 0;

    event->kind = EVENT_MOUSE_PATH;
    if (path->type != JSON_LIST) {
        return event_error(error, lib_strdup("`path` must be an array of [x, y] steps."));
    }
    if (path->count < 1 || path->count > MAX_PATH_STEPS) {
        return event_error(error, lib_msprintf("`path` must contain 1..%d steps.", MAX_PATH_STEPS));
    }
    for (step = path->first; step != NULL; step = step->next, i++) {
        const json_t *value;

        if (step->type != JSON_LIST || step->count != 2) {
            return event_error(error, lib_msprintf("`path[%d]` must be an [x, y] pair.", i));
        }
        for (value = step->first; value != NULL; value = value->next) {
            if (value->type != JSON_INTEGER) {
                return event_error(error, lib_msprintf("`path[%d]` must hold integers.", i));
            }
            if (value->integer < -MAX_MOUSE_MOTION || value->integer > MAX_MOUSE_MOTION) {
                return event_error(error, lib_msprintf("`path[%d]` values must be -%d..%d.", i,
                                                       MAX_MOUSE_MOTION, MAX_MOUSE_MOTION));
            }
        }
    }
    event->path = path;
    event->interval = MIN_PATH_INTERVAL;
    return (int_member(object, "", "interval_ms", MIN_PATH_INTERVAL, MAX_PATH_INTERVAL,
                       &event->interval, error) < 0) ? -1 : 0;
}

static int parse_mouse_event(const json_t *object, input_event_t *event, char **error)
{
    static const char * const allowed[] = {
        "kind", "inputs", "transition", "move", "wheel", "path", "interval_ms", NULL
    };
    int inputs = json_get(object, "inputs") != NULL;
    int move = json_get(object, "move") != NULL;
    int wheel = json_get(object, "wheel") != NULL;
    int path = json_get(object, "path") != NULL;
    int found;

    if (check_members(object, allowed, error) < 0) {
        return -1;
    }
    if (inputs + move + wheel + path != 1) {
        return event_error(error, lib_strdup("A mouse event needs exactly one of `inputs`, "
                                             "`move`, `wheel`, or `path`."));
    }
    if (!inputs && json_get(object, "transition") != NULL) {
        return event_error(error, lib_strdup("`transition` is only valid with `inputs`."));
    }
    if (!path && json_get(object, "interval_ms") != NULL) {
        return event_error(error, lib_strdup("`interval_ms` is only valid with `path`."));
    }
    if (inputs) {
        return parse_mouse_buttons(object, event, error);
    }
    if (path) {
        return parse_mouse_path(object, event, error);
    }
    if (move) {
        event->kind = EVENT_MOUSE_MOVE;
        found = parse_pair(object, "move", "x", "y", MAX_MOUSE_MOTION, &event->x, &event->y, error);
        if (found == 0) {
            return event_error(error, lib_strdup("`move` must have `x` or `y`."));
        }
    } else {
        event->kind = EVENT_MOUSE_WHEEL;
        found = parse_pair(object, "wheel", "vertical", "horizontal", MAX_MOUSE_DETENTS,
                           &event->wheel_v, &event->wheel_h, error);
        if (found >= 0 && event->wheel_v == 0 && event->wheel_h == 0) {
            return event_error(error, lib_strdup("`wheel` must turn at least one wheel."));
        }
    }
    return (found < 0) ? -1 : 0;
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
        return parse_mouse_event(json, event, error);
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

/** \brief  What the mouse does next */
typedef struct mouse_report_s {
    unsigned int buttons;
    int x;
    int y;
    int wheel_v;
    int wheel_h;
    int wait;               /* frames after the previous report */
} mouse_report_t;

typedef struct mouse_axis_s {
    int shown;              /* POT value */
    int behind;             /* POT counts still to show */
} mouse_axis_t;

static int mouse_attached = 0;
static unsigned int mouse_buttons = 0;
static mouse_axis_t mouse_x;    /* the pointer stays where it is while there is no mouse */
static mouse_axis_t mouse_y;

/** \brief  Reports waiting for their turn, a ring buffer */
static mouse_report_t mouse_reports[MAX_MOUSE_REPORTS];
static int mouse_first = 0;
static int mouse_count = 0;
static unsigned int mouse_last_buttons = 0; /* as the last of them leaves them */
static int mouse_frames = 0;                /* frames since the previous report */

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
    int i;

    if (port == JOYPORT_1) {
        for (i = 0; i < MOUSE_BUTTONS; i++) {
            if (mouse_buttons & (1U << i)) {
                wanted |= button_lines[i];
            }
        }
    }
    if (wanted != applied_directions[port]) {
        unsigned int other = joystick_inject_get((unsigned int)port) & ~applied_directions[port];

        joystick_inject_set((unsigned int)port, (uint16_t)(other | wanted));
        applied_directions[port] = wanted;
    }
}

/** \brief  Put the pointer on the POT lines of port 1, or leave them alone */
static void apply_pots(void)
{
    joystick_inject_pot(JOYPORT_1, mouse_attached,
                        (uint8_t)(mouse_x.shown & 0x7f), (uint8_t)(mouse_y.shown & 0x7f));
}

static int clamp(int value, int limit)
{
    return (value > limit) ? limit : (value < -limit) ? -limit : value;
}

/** \brief  Move \a axis by \a counts; a 1351 changes the POT value by two for each */
static void move_axis(mouse_axis_t *axis, int counts)
{
    axis->behind = clamp(axis->behind + 2 * counts, MOUSE_POT_BEHIND);
}

static void show_axis(mouse_axis_t *axis)
{
    int step = clamp(axis->behind, MOUSE_POT_STEP);

    axis->shown = (axis->shown + step) & 0x7f;
    axis->behind -= step;
}

/** \brief  Send the report that is due, if any, and move the pointer on */
static void mouse_poll_frame(void)
{
    if (!mouse_attached) {
        return;
    }
    mouse_frames++;
    if (mouse_count > 0 && mouse_frames >= mouse_reports[mouse_first].wait) {
        const mouse_report_t *report = &mouse_reports[mouse_first];

        mouse_buttons = report->buttons;
        move_axis(&mouse_x, clamp(report->x, MOUSE_MOVE_LIMIT) - report->wheel_h * MOUSE_WHEEL_H);
        move_axis(&mouse_y, report->wheel_v * MOUSE_WHEEL_V - clamp(report->y, MOUSE_MOVE_LIMIT));
        mouse_first = (mouse_first + 1) % MAX_MOUSE_REPORTS;
        mouse_count--;
        mouse_frames = 0;
    }
    show_axis(&mouse_x);
    show_axis(&mouse_y);
    apply_pots();
}

/** \brief  Number of reports \a event adds */
static int mouse_reports_for(const input_event_t *event)
{
    switch (event->kind) {
        case EVENT_MOUSE_BUTTONS:
            return (event->transition == TRANSITION_TAP) ? 2 : 1;
        case EVENT_MOUSE_MOVE:
            return 1;
        case EVENT_MOUSE_WHEEL:
            return abs(event->wheel_v) + abs(event->wheel_h);
        case EVENT_MOUSE_PATH:
            return event->path->count;
        default:
            return 0;
    }
}

static void add_report(int x, int y, int wheel_v, int wheel_h, int wait)
{
    mouse_report_t *report = &mouse_reports[(mouse_first + mouse_count) % MAX_MOUSE_REPORTS];

    report->buttons = mouse_last_buttons;
    report->x = x;
    report->y = y;
    report->wheel_v = wheel_v;
    report->wheel_h = wheel_h;
    report->wait = wait;
    mouse_count++;
}

/** \brief  Queue the reports of a mouse event; the caller has checked the room */
static void apply_mouse_event(const input_event_t *event)
{
    const json_t *step;
    int i, wait;

    if (!mouse_attached) {
        mouse_attached = 1;
        mouse_frames = 0;
        mouse_x.behind = 0;
        mouse_y.behind = 0;
        apply_pots();
    }
    switch (event->kind) {
        case EVENT_MOUSE_BUTTONS:
            if (event->transition == TRANSITION_RELEASE) {
                mouse_last_buttons &= ~event->buttons;
            } else {
                mouse_last_buttons |= event->buttons;
            }
            add_report(0, 0, 0, 0, 0);
            if (event->transition == TRANSITION_TAP) {
                mouse_last_buttons &= ~event->buttons;
                add_report(0, 0, 0, 0, MOUSE_TAP_FRAMES);
            }
            break;
        case EVENT_MOUSE_MOVE:
            add_report(event->x, event->y, 0, 0, 0);
            break;
        case EVENT_MOUSE_WHEEL:
            for (i = 0; i < abs(event->wheel_v); i++) {
                add_report(0, 0, (event->wheel_v > 0) ? 1 : -1, 0, 0);
            }
            for (i = 0; i < abs(event->wheel_h); i++) {
                add_report(0, 0, 0, (event->wheel_h > 0) ? 1 : -1, 0);
            }
            break;
        case EVENT_MOUSE_PATH:
            /* milliseconds to frames, rounded */
            wait = (int)((event->interval * machine_get_cycles_per_second() / 1000
                          + machine_get_cycles_per_frame() / 2) / machine_get_cycles_per_frame());
            for (step = event->path->first; step != NULL; step = step->next) {
                add_report((int)step->first->integer, (int)step->first->next->integer, 0, 0,
                           (step == event->path->first) ? 0 : wait);
            }
            break;
        default:
            break;
    }
}

/** \brief  Take the mouse away, so port 1 is a joystick port again */
static void release_mouse(void)
{
    mouse_attached = 0;
    mouse_buttons = 0;
    mouse_last_buttons = 0;
    mouse_count = 0;
    apply_pots();
}

/** \brief  Check that the reports of a batch fit into the queue
 *
 * A `release_all` empties it, but what comes before that is queued too.
 *
 * \return  1 if they do, else 0
 */
static int mouse_batch_fits(const input_event_t *events, int count, int *needed, int *room)
{
    int i;

    *needed = 0;
    *room = MAX_MOUSE_REPORTS - mouse_count;
    for (i = 0; i < count; i++) {
        if (events[i].kind == EVENT_RELEASE_ALL) {
            if (*needed > *room) {
                return 0;
            }
            *needed = 0;
            *room = MAX_MOUSE_REPORTS;
        }
        *needed += mouse_reports_for(&events[i]);
    }
    return *needed <= *room;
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
    release_mouse();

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

    mouse_poll_frame();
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

    names = lib_strdup("");
    for (i = 0; i < MOUSE_BUTTONS; i++) {
        if (mouse_buttons & (1U << i)) {
            names = append_name(names, button_names[i]);
        }
    }
    json = lib_msprintf("{\"attached\":%s,\"inputs\":[%s],\"pending\":%d}",
                        mouse_attached ? "true" : "false", names, mouse_count);
    restapi_add_raw(resp, "mouse", json);
    lib_free(json);
    lib_free(names);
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
    json = json_parse(text, req->body_length, &error);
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
    int count, index, needed, room, i;

    if (json == NULL) {
        return;
    }
    /* the events point into it */
    count = parse_batch(json, events, &index, &error);
    if (count < 0) {
        resp->status = RESTAPI_HTTP_BAD_REQUEST;
        if (index >= 0) {
            restapi_error(resp, "events[%d]: %s", index, error);
        } else {
            restapi_error(resp, "%s", error);
        }
        lib_free(error);
        json_free(json);
        return;
    }

    /* a batch that cannot be applied as a whole changes nothing */
    for (i = 0; i < count; i++) {
        if (events[i].kind == EVENT_KEYS && events[i].transition == TRANSITION_TAP) {
            new_taps++;
        }
    }
    if (tap_count + new_taps > MAX_TAPS) {
        resp->status = RESTAPI_HTTP_TOO_MANY_REQUESTS;
        restapi_error(resp, "The batch needs %d key taps and the queue has room for %d.",
                      new_taps, MAX_TAPS - tap_count);
        json_free(json);
        return;
    }
    if (!mouse_batch_fits(events, count, &needed, &room)) {
        resp->status = RESTAPI_HTTP_TOO_MANY_REQUESTS;
        restapi_error(resp, "The batch needs %d mouse reports and the queue has room for %d; "
                      "wait for `mouse.pending` to fall.", needed, room);
        json_free(json);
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
            default:
                apply_mouse_event(&events[i]);
                break;
        }
    }
    json_free(json);
    add_state(resp, &answered);
}
