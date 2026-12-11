/** \file   restapi_input.h
 *  \brief  REST API machine:input - header
 *
 *  \author Enver Haase <enver.haase@infraleap.com>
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

#ifndef VICE_RESTAPI_INPUT_H
#define VICE_RESTAPI_INPUT_H

#include "restapi_http.h"

void restapi_input_get(restapi_request_t *req, restapi_response_t *resp);
void restapi_input_post(restapi_request_t *req, restapi_response_t *resp);

/** \brief  Advance the pending taps; called once per frame */
void restapi_input_poll(void);

/** \brief  Let go of everything the API holds, and drop the pending taps */
void restapi_input_release_all(void);

#endif
