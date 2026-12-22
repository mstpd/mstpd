/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Weidmueller Interface GmbH & Co. KG */

#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <math.h>

#include "json_utils.h"

/** Check whether a cJSON number is finite, non-negative, and integral.
 * @param field JSON value to inspect.
 * @return true for an unsigned integer value; otherwise false.
 */
static bool cjson_is_uint(cJSON *field)
{
    if(!cJSON_IsNumber(field))
        return false;

    double value = field->valuedouble;
    double integer_part;
    return isfinite(value) && value >= 0
        && modf(value, &integer_part) == 0;
}

field_result_t get_json_uint(cJSON *parent, const char *key,
                             unsigned int type_max, unsigned int *out)
{
    cJSON *field = cJSON_GetObjectItemCaseSensitive(parent, key);
    if(!field)
        return FIELD_ABSENT;
    if(!cjson_is_uint(field))
        return FIELD_INVALID;

    double value = field->valuedouble;
    *out = value > type_max ? type_max : (unsigned int)value;
    return FIELD_VALID;
}

field_result_t get_json_protocol_version(cJSON *parent, const char *key,
                                         protocol_version_t *out)
{
    cJSON *field = cJSON_GetObjectItemCaseSensitive(parent, key);
    if(!field)
        return FIELD_ABSENT;
    if(!cJSON_IsString(field))
        return FIELD_INVALID;

    const char *value = field->valuestring;
    if(!strcmp(value, "stp"))
        *out = protoSTP;
    else if(!strcmp(value, "rstp"))
        *out = protoRSTP;
    else if(!strcmp(value, "mstp"))
        *out = protoMSTP;
    else
        return FIELD_INVALID;

    return FIELD_VALID;
}

field_result_t get_json_bool(cJSON *parent, const char *key, bool *out)
{
    cJSON *field = cJSON_GetObjectItemCaseSensitive(parent, key);
    if(!field)
        return FIELD_ABSENT;
    if(!cJSON_IsBool(field))
        return FIELD_INVALID;

    *out = cJSON_IsTrue(field);
    return FIELD_VALID;
}

field_result_t get_json_admin_p2p(cJSON *parent, const char *key,
                                  admin_p2p_t *out)
{
    cJSON *field = cJSON_GetObjectItemCaseSensitive(parent, key);
    if(!field)
        return FIELD_ABSENT;
    if(!cJSON_IsString(field))
        return FIELD_INVALID;

    const char *value = field->valuestring;
    if(!strcmp(value, "auto"))
        *out = p2pAuto;
    else if(!strcmp(value, "yes"))
        *out = p2pForceTrue;
    else if(!strcmp(value, "no"))
        *out = p2pForceFalse;
    else
        return FIELD_INVALID;

    return FIELD_VALID;
}

bool parse_decimal_prefix(const char *s, const char **end, unsigned int *out)
{
    unsigned int value = 0;
    const char *p;

    for(p = s; *p >= '0' && *p <= '9'; ++p)
    {
        unsigned int digit = (unsigned int)(*p - '0');
        value = value > (UINT_MAX - digit) / 10 ? UINT_MAX
                                                 : value * 10 + digit;
    }
    if(p == s)
        return false;

    *end = p;
    *out = value;
    return true;
}

bool parse_index_list(cJSON *list_json, unsigned int min_index,
                      unsigned int max_index, unsigned int value,
                      __u16 *array)
{
    if(!cJSON_IsArray(list_json))
        return false;

    cJSON *item;
    cJSON_ArrayForEach(item, list_json)
    {
        if(!cJSON_IsString(item))
            return false;

        const char *end;
        unsigned int first, last;
        if(!parse_decimal_prefix(item->valuestring, &end, &first)
           || first < min_index || first > max_index)
            return false;

        last = first;
        if(*end == '-'
           && (!parse_decimal_prefix(end + 1, &end, &last)
               || last < min_index || last > max_index))
            return false;
        if(*end != '\0')
            return false;

        if(first > last)
        {
            unsigned int tmp = first;
            first = last;
            last = tmp;
        }

        unsigned int idx;
        for(idx = first; idx <= last; ++idx)
            array[idx] = (__u16)value;
    }
    return true;
}
