/*
 * BRLTTY - A background process providing access to the console screen (when in
 *          text mode) for a blind person using a refreshable braille display.
 *
 * Copyright (C) 1995-2022 by The BRLTTY Developers.
 *
 * BRLTTY comes with ABSOLUTELY NO WARRANTY.
 *
 * This is free software, placed under the terms of the
 * GNU Lesser General Public License, as published by the Free Software
 * Foundation; either version 2.1 of the License, or (at your option) any
 * later version. Please see the file LICENSE-LGPL for details.
 *
 * Web Page: http://brltty.app/
 *
 * This software is maintained by Dave Mielke <dave@mielke.cc>.
 */

#include "prologue.h"

#include <stdio.h>
#include <string.h>

#include "scr_driver.h"

#include "async_handle.h"
#include "async_io.h"
#include "file.h"
#include "log.h"

#include <pty.h>

static FileDescriptor master;
static AsyncHandle outputMonitor, inputMonitor;
static size_t cols, rows;
static ScreenCharacter *screen = NULL;
static size_t posx = 0, posy = 0;
static int character, last;
static char intermediateBuffer[4];
static size_t intermediateLength = 0;
static char parameterBuffer[64];
static size_t parameterLength = 0;

typedef struct {
  enum {
    INPUT_MISSING,
    INPUT_NUMBER,
    INPUT_STRING
  }			type;
  union {
    int number;
    char *string;
  };
} Parameter;

static Parameter parameterList[24];
static size_t parameterListLength = 0;

static void
logParameterList() {
  size_t i;
  for (i = 0; i != parameterListLength; ++i) {
    const Parameter *param = &parameterList[i];
    switch (param->type) {
    case INPUT_MISSING:
      logMessage(LOG_DEBUG, "parameter %lu: missing", i);
      break;
    case INPUT_STRING:
      logMessage(LOG_DEBUG, "parameter %lu: string %s", i, param->string);
      break;
    case INPUT_NUMBER:
      logMessage(LOG_DEBUG, "parameter %lu: number %d", i, param->number);
      break;
    default:
      break;
    }
  }
}

static int
splitParameter() {
  char *ptr, *out;
  Parameter *ip;
  size_t i;

  for (i = 0; i < parameterListLength; ++i) {
    if (parameterList[i].type == INPUT_STRING)
      free(parameterList[i].string);
  }
  parameterListLength = 0;

  if (parameterLength == 0)
    return 1;

  ip = &parameterList[0];
  ptr = parameterBuffer;
  while ((out = strsep(&ptr, ";")) != NULL) {
    if (*out == '\0')
      ip->type = INPUT_MISSING;
    else {
      if (strchr(out, ':') != NULL) {
	ip->type = INPUT_STRING;
	ip->string = strdup(out);
      } else {
	char *end;
	ip->type = INPUT_NUMBER;
	ip->number = strtoll(out, &end, 10);
	if (end == out || *end != '\0')
	  return 0;
      }
    }
    ip = &parameterList[++parameterListLength];
    if (parameterListLength == ARRAY_COUNT(parameterList))
      return 0;
  }

  logParameterList();

  return 1;
}

static void
describe_Pseudoterminal (ScreenDescription *description) {
  description->rows = rows;
  description->cols = cols;
  description->posx = posx;
  description->posy = posy;
  description->number = 1;
}

static int
readCharacters_Pseudoterminal (const ScreenBox *box, ScreenCharacter *buffer) {
  size_t row, col;

  if (!validateScreenBox(box, cols, rows)) return 0;

  for (row=box->top; row<box->top+box->height; ++row)
    for (col=box->left; col<box->left+box->width; ++col) {
      buffer->text = screen[row * cols + col].text;
      buffer->attributes = screen[row * cols + col].attributes;
      buffer++;
    }
  return 1;
}

/* Command table entry. */
typedef struct {
  int		ch;
  const char     *interm;
  int		type;
} CommandTableEntry;

/* Escape commands. */
enum input_esc_type {
  INPUT_ESC_DECALN,
  INPUT_ESC_DECKPAM,
  INPUT_ESC_DECKPNM,
  INPUT_ESC_DECRC,
  INPUT_ESC_DECSC,
  INPUT_ESC_HTS,
  INPUT_ESC_IND,
  INPUT_ESC_NEL,
  INPUT_ESC_RI,
  INPUT_ESC_RIS,
  INPUT_ESC_SCSG0_OFF,
  INPUT_ESC_SCSG0_ON,
  INPUT_ESC_SCSG1_OFF,
  INPUT_ESC_SCSG1_ON,
  INPUT_ESC_ST,
};

/* Escape command table. */
static const CommandTableEntry input_esc_table[] = {
  { '0', "(", INPUT_ESC_SCSG0_ON },
  { '0', ")", INPUT_ESC_SCSG1_ON },
  { '7', "",  INPUT_ESC_DECSC },
  { '8', "",  INPUT_ESC_DECRC },
  { '8', "#", INPUT_ESC_DECALN },
  { '=', "",  INPUT_ESC_DECKPAM },
  { '>', "",  INPUT_ESC_DECKPNM },
  { 'B', "(", INPUT_ESC_SCSG0_OFF },
  { 'B', ")", INPUT_ESC_SCSG1_OFF },
  { 'D', "",  INPUT_ESC_IND },
  { 'E', "",  INPUT_ESC_NEL },
  { 'H', "",  INPUT_ESC_HTS },
  { 'M', "",  INPUT_ESC_RI },
  { '\\', "", INPUT_ESC_ST },
  { 'c', "",  INPUT_ESC_RIS },
};

/* Control (CSI) commands. */
enum input_csi_type {
  INPUT_CSI_CBT,
  INPUT_CSI_CNL,
  INPUT_CSI_CPL,
  INPUT_CSI_CUB,
  INPUT_CSI_CUD,
  INPUT_CSI_CUF,
  INPUT_CSI_CUP,
  INPUT_CSI_CUU,
  INPUT_CSI_DA,
  INPUT_CSI_DA_TWO,
  INPUT_CSI_DCH,
  INPUT_CSI_DECSCUSR,
  INPUT_CSI_DECSTBM,
  INPUT_CSI_DL,
  INPUT_CSI_DSR,
  INPUT_CSI_ECH,
  INPUT_CSI_ED,
  INPUT_CSI_EL,
  INPUT_CSI_HPA,
  INPUT_CSI_ICH,
  INPUT_CSI_IL,
  INPUT_CSI_MODOFF,
  INPUT_CSI_MODSET,
  INPUT_CSI_RCP,
  INPUT_CSI_REP,
  INPUT_CSI_RM,
  INPUT_CSI_RM_PRIVATE,
  INPUT_CSI_SCP,
  INPUT_CSI_SD,
  INPUT_CSI_SGR,
  INPUT_CSI_SM,
  INPUT_CSI_SM_PRIVATE,
  INPUT_CSI_SU,
  INPUT_CSI_TBC,
  INPUT_CSI_VPA,
  INPUT_CSI_WINOPS,
  INPUT_CSI_XDA,
};

/* Control (CSI) command table. */
static const CommandTableEntry input_csi_table[] = {
  { '@', "",  INPUT_CSI_ICH },
  { 'A', "",  INPUT_CSI_CUU },
  { 'B', "",  INPUT_CSI_CUD },
  { 'C', "",  INPUT_CSI_CUF },
  { 'D', "",  INPUT_CSI_CUB },
  { 'E', "",  INPUT_CSI_CNL },
  { 'F', "",  INPUT_CSI_CPL },
  { 'G', "",  INPUT_CSI_HPA },
  { 'H', "",  INPUT_CSI_CUP },
  { 'J', "",  INPUT_CSI_ED },
  { 'K', "",  INPUT_CSI_EL },
  { 'L', "",  INPUT_CSI_IL },
  { 'M', "",  INPUT_CSI_DL },
  { 'P', "",  INPUT_CSI_DCH },
  { 'S', "",  INPUT_CSI_SU },
  { 'T', "",  INPUT_CSI_SD },
  { 'X', "",  INPUT_CSI_ECH },
  { 'Z', "",  INPUT_CSI_CBT },
  { '`', "",  INPUT_CSI_HPA },
  { 'b', "",  INPUT_CSI_REP },
  { 'c', "",  INPUT_CSI_DA },
  { 'c', ">", INPUT_CSI_DA_TWO },
  { 'd', "",  INPUT_CSI_VPA },
  { 'f', "",  INPUT_CSI_CUP },
  { 'g', "",  INPUT_CSI_TBC },
  { 'h', "",  INPUT_CSI_SM },
  { 'h', "?", INPUT_CSI_SM_PRIVATE },
  { 'l', "",  INPUT_CSI_RM },
  { 'l', "?", INPUT_CSI_RM_PRIVATE },
  { 'm', "",  INPUT_CSI_SGR },
  { 'm', ">", INPUT_CSI_MODSET },
  { 'n', "",  INPUT_CSI_DSR },
  { 'n', ">", INPUT_CSI_MODOFF },
  { 'q', " ", INPUT_CSI_DECSCUSR },
  { 'q', ">", INPUT_CSI_XDA },
  { 'r', "",  INPUT_CSI_DECSTBM },
  { 's', "",  INPUT_CSI_SCP },
  { 't', "",  INPUT_CSI_WINOPS },
  { 'u', "",  INPUT_CSI_RCP },
};

typedef struct {
  char character;
  const char *intermediate;
} FindCommandData;

static int
compareCommand(const void *key, const void *value) {
  const FindCommandData *fcd = key;
  const CommandTableEntry *entry = value;

  if (fcd->character != entry->ch)
    return fcd->character - entry->ch;

  return strcmp(fcd->intermediate, entry->interm);
}

static inline CommandTableEntry *
findCommand(const CommandTableEntry *table, size_t count) {
  const FindCommandData fcd = {
    .character = character,
    .intermediate = intermediateBuffer
  };

  return bsearch(&fcd, table, count, sizeof(*table), compareCommand);
}

static void enter_ground() {
}

static void input_clear() {
}

static void input_enter_dcs() {
}

static void enter_apc() {
}

static void exit_apc() {
}

static void enter_rename() {
}

static void exit_rename() {
}

static void enter_osc() {
}

static void exit_osc() {
}

static int
print() {
  screen[posy * cols + posx].text = character;
  if (posx < cols) ++posx;
  if (posx == cols) {
    posx = 0;
    ++posy;
  }
  if (posy == rows) --posy;

  return 1;
}

static int
top_bit_set() {
  return 1;
}

static int
c0_dispatch() {
  switch (character) {
  case '\000':
    break;
  case '\007':
    break;
  case '\010':
    if (posx) --posx;
    break;
  case '\011': /* HT */
    break;
  case '\012':
  case '\013':
  case '\014':
    ++posy;
    if (posy == rows) --posy;
    break;
  case '\015':
    posx = 0;
    break;
  default:
    logMessage(LOG_WARNING, "Unknown '%c'", character);
    break;
  }
  return 1;
}

#define INPUT_DISCARD 0x01
static int flags = 0;

static int
esc_dispatch() {
  CommandTableEntry *entry;

  if (flags & INPUT_DISCARD)
    return 1;

  logMessage(LOG_DEBUG, "%s: '%c', %s", __func__, character, intermediateBuffer);

  entry = findCommand(input_esc_table, ARRAY_COUNT(input_esc_table));
  if (entry == NULL) {
    logMessage(LOG_DEBUG, "%s: unknown '%c'", __func__, character);
    return 1;
  }

  switch (entry->type) {
  case INPUT_ESC_RIS:
    break;
  case INPUT_ESC_IND:
    break;
  case INPUT_ESC_NEL:
    break;
  case INPUT_ESC_HTS:
    break;
  case INPUT_ESC_RI:
    break;
  case INPUT_ESC_DECKPAM:
    break;
  case INPUT_ESC_DECKPNM:
    break;
  case INPUT_ESC_DECSC:
    break;
  case INPUT_ESC_DECRC:
    break;
  case INPUT_ESC_DECALN:
    break;
  case INPUT_ESC_SCSG0_ON:
    break;
  case INPUT_ESC_SCSG0_OFF:
    break;
  case INPUT_ESC_SCSG1_ON:
    break;
  case INPUT_ESC_SCSG1_OFF:
    break;
  case INPUT_ESC_ST:
    /* ST terminates OSC but the state transition already did it. */
    break;
  }

  last = -1;

  return 1;
}

static int
csi_dispatch() {
  CommandTableEntry *entry;

  if (flags & INPUT_DISCARD)
    return 1;

  logMessage(LOG_DEBUG, "%s: '%c' \"%s\" \"%s\"",
	     __func__, character, intermediateBuffer, parameterBuffer);

  if (!splitParameter()) return 1;

  entry = findCommand(input_csi_table, ARRAY_COUNT(input_csi_table));

  if (entry == NULL) {
    logMessage(LOG_DEBUG, "%s: unknown '%c'", __func__, character);
    return 1;
  }

  switch (entry->type) {
  case INPUT_CSI_CBT:
		/* Find the previous tab point, n times. */
		break;
	case INPUT_CSI_CUB:
		break;
	case INPUT_CSI_CUD:
		break;
	case INPUT_CSI_CUF:
		break;
	case INPUT_CSI_CUP:
		break;
	case INPUT_CSI_MODSET:
		break;
	case INPUT_CSI_MODOFF:
		break;
	case INPUT_CSI_WINOPS:
		break;
	case INPUT_CSI_CUU:
		break;
	case INPUT_CSI_CNL:
		break;
	case INPUT_CSI_CPL:
		break;
	case INPUT_CSI_DA:
		break;
	case INPUT_CSI_DA_TWO:
		break;
	case INPUT_CSI_ECH:
		break;
	case INPUT_CSI_DCH:
		break;
	case INPUT_CSI_DECSTBM:
		break;
	case INPUT_CSI_DL:
		break;
	case INPUT_CSI_DSR:
		break;
	case INPUT_CSI_ED:
		break;
	case INPUT_CSI_EL:
		break;
	case INPUT_CSI_HPA:
		break;
	case INPUT_CSI_ICH:
		break;
	case INPUT_CSI_IL:
		break;
	case INPUT_CSI_REP:
		break;
	case INPUT_CSI_RCP:
		break;
	case INPUT_CSI_RM:
		break;
	case INPUT_CSI_RM_PRIVATE:
		break;
	case INPUT_CSI_SCP:
		break;
	case INPUT_CSI_SGR:
		break;
	case INPUT_CSI_SM:
		break;
	case INPUT_CSI_SM_PRIVATE:
		break;
	case INPUT_CSI_SU:
		break;
	case INPUT_CSI_SD:
		break;
	case INPUT_CSI_TBC:
		break;
	case INPUT_CSI_VPA:
		break;
	case INPUT_CSI_DECSCUSR:
		break;
	case INPUT_CSI_XDA:
		break;

	}

  last = -1;

  return 1;
}

static inline int
addCharacter(char *buffer, size_t *length, const size_t size) {
  if (*length + 1 == size) {
    flags |= INPUT_DISCARD;
    return 1;
  }

  buffer[*length] = character;
  *length += 1;
  buffer[*length] = 0;

  return 1;
}

static int
intermediate() {
  return addCharacter(intermediateBuffer, &intermediateLength, sizeof(intermediateBuffer));
}

static int
parameter() {
  return addCharacter(parameterBuffer, &parameterLength, sizeof(parameterBuffer));
}

typedef struct State State;

typedef struct {
  int first, last;
  int (*handler)();
  const State *state;
} Transition;

struct State {
  const char *name;
  void (*enter)();
  void (*exit)();
  const Transition *transitions;
};

// ---

#define INPUT_STATE_ANYWHERE \
	{ 0x18, 0x18, c0_dispatch, &input_state_ground }, \
	{ 0x1a, 0x1a, c0_dispatch, &input_state_ground }, \
	{ 0x1b, 0x1b, NULL,		 &input_state_esc_enter }

/* Forward declarations of state tables. */
static const Transition input_state_ground_table[];
static const Transition input_state_esc_enter_table[];
static const Transition input_state_esc_intermediate_table[];
static const Transition input_state_csi_enter_table[];
static const Transition input_state_csi_parameter_table[];
static const Transition input_state_csi_intermediate_table[];
static const Transition input_state_csi_ignore_table[];
static const Transition input_state_dcs_enter_table[];
static const Transition input_state_dcs_parameter_table[];
static const Transition input_state_dcs_intermediate_table[];
static const Transition input_state_dcs_handler_table[];
static const Transition input_state_dcs_escape_table[];
static const Transition input_state_dcs_ignore_table[];
static const Transition input_state_osc_string_table[];
static const Transition input_state_apc_string_table[];
static const Transition input_state_rename_string_table[];
static const Transition input_state_consume_st_table[];

/* ground state definition. */
static const State input_state_ground = {
	.name = "ground",
	.enter = enter_ground,
	.exit = NULL,
	.transitions = input_state_ground_table
};

/* esc_enter state definition. */
static const State input_state_esc_enter = {
	"esc_enter",
	input_clear, NULL,
	input_state_esc_enter_table
};

/* esc_intermediate state definition. */
static const State input_state_esc_intermediate = {
	"esc_intermediate",
	NULL, NULL,
	input_state_esc_intermediate_table
};

/* csi_enter state definition. */
static const State input_state_csi_enter = {
	"csi_enter",
	input_clear, NULL,
	input_state_csi_enter_table
};

/* csi_parameter state definition. */
static const State input_state_csi_parameter = {
	"csi_parameter",
	NULL, NULL,
	input_state_csi_parameter_table
};

/* csi_intermediate state definition. */
static const State input_state_csi_intermediate = {
	"csi_intermediate",
	NULL, NULL,
	input_state_csi_intermediate_table
};

/* csi_ignore state definition. */
static const State input_state_csi_ignore = {
	"csi_ignore",
	NULL, NULL,
	input_state_csi_ignore_table
};

/* dcs_enter state definition. */
static const State input_state_dcs_enter = {
	"dcs_enter",
	input_enter_dcs, NULL,
	input_state_dcs_enter_table
};

/* dcs_parameter state definition. */
static const State input_state_dcs_parameter = {
	"dcs_parameter",
	NULL, NULL,
	input_state_dcs_parameter_table
};

/* dcs_intermediate state definition. */
static const State input_state_dcs_intermediate = {
	"dcs_intermediate",
	NULL, NULL,
	input_state_dcs_intermediate_table
};

/* dcs_handler state definition. */
static const State input_state_dcs_handler = {
	"dcs_handler",
	NULL, NULL,
	input_state_dcs_handler_table
};

/* dcs_escape state definition. */
static const State input_state_dcs_escape = {
	"dcs_escape",
	NULL, NULL,
	input_state_dcs_escape_table
};

/* dcs_ignore state definition. */
static const State input_state_dcs_ignore = {
	"dcs_ignore",
	NULL, NULL,
	input_state_dcs_ignore_table
};

/* osc_string state definition. */
static const State input_state_osc_string = {
	"osc_string",
	enter_osc, exit_osc,
	input_state_osc_string_table
};

/* apc_string state definition. */
static const State input_state_apc_string = {
	"apc_string",
	enter_apc, exit_apc,
	input_state_apc_string_table
};

/* rename_string state definition. */
static const State input_state_rename_string = {
	"rename_string",
	enter_rename, exit_rename,
	input_state_rename_string_table
};

/* consume_st state definition. */
static const State input_state_consume_st = {
	"consume_st",
	enter_rename, NULL, /* rename also waits for ST */
	input_state_consume_st_table
};

#define BEGIN_TRANSITION_TABLE(name) static const Transition name[] = { INPUT_STATE_ANYWHERE, 
#define TRANSITION(first, last, handler, state) { first, last, handler, state },
#define END_TRANSITION_TABLE { -1, -1, NULL, NULL } };

BEGIN_TRANSITION_TABLE(input_state_ground_table)
  TRANSITION(0x00, 0x17, c0_dispatch,	 NULL)
  TRANSITION(0x19, 0x19, c0_dispatch,	 NULL)
  TRANSITION(0x1C, 0x1F, c0_dispatch, NULL)
  TRANSITION(0x20, 0x7E, print, NULL)
  TRANSITION(0x7F, 0x7F, NULL, NULL)
  TRANSITION(0x80, 0xFF, top_bit_set, NULL)
END_TRANSITION_TABLE

BEGIN_TRANSITION_TABLE(input_state_esc_enter_table)
  TRANSITION( 0x00, 0x17, c0_dispatch,  NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch,  NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch,  NULL )
  TRANSITION( 0x20, 0x2f, intermediate, &input_state_esc_intermediate )
  TRANSITION( 0x30, 0x4f, esc_dispatch, &input_state_ground )
  TRANSITION( 0x50, 0x50, NULL,		  &input_state_dcs_enter )
  TRANSITION( 0x51, 0x57, esc_dispatch, &input_state_ground )
  TRANSITION( 0x58, 0x58, NULL,		  &input_state_consume_st )
  TRANSITION( 0x59, 0x59, esc_dispatch, &input_state_ground )
  TRANSITION( 0x5a, 0x5a, esc_dispatch, &input_state_ground )
  TRANSITION( 0x5b, 0x5b, NULL,		  &input_state_csi_enter )
  TRANSITION( 0x5c, 0x5c, esc_dispatch, &input_state_ground )
  TRANSITION( 0x5d, 0x5d, NULL,		  &input_state_osc_string )
  TRANSITION( 0x5e, 0x5e, NULL,		  &input_state_consume_st )
  TRANSITION( 0x5f, 0x5f, NULL,		  &input_state_apc_string )
  TRANSITION( 0x60, 0x6a, esc_dispatch, &input_state_ground )
  TRANSITION( 0x6b, 0x6b, NULL,		  &input_state_rename_string )
  TRANSITION( 0x6c, 0x7e, esc_dispatch, &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		  NULL )
END_TRANSITION_TABLE

/* esc_intermediate state table. */
BEGIN_TRANSITION_TABLE(input_state_esc_intermediate_table)
  TRANSITION( 0x00, 0x17, c0_dispatch,  NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch,  NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch,  NULL )
  TRANSITION( 0x20, 0x2f, intermediate, NULL )
  TRANSITION( 0x30, 0x7e, esc_dispatch, &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		  NULL )
END_TRANSITION_TABLE

/* csi_enter state table. */
BEGIN_TRANSITION_TABLE(input_state_csi_enter_table)
  TRANSITION( 0x00, 0x17, c0_dispatch,  NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch,  NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch,  NULL )
  TRANSITION( 0x20, 0x2f, intermediate, &input_state_csi_intermediate )
  TRANSITION( 0x30, 0x39, parameter,	  &input_state_csi_parameter )
  TRANSITION( 0x3a, 0x3a, parameter,	  &input_state_csi_parameter )
  TRANSITION( 0x3b, 0x3b, parameter,	  &input_state_csi_parameter )
  TRANSITION( 0x3c, 0x3f, intermediate, &input_state_csi_parameter )
  TRANSITION( 0x40, 0x7e, csi_dispatch, &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		  NULL )
END_TRANSITION_TABLE

BEGIN_TRANSITION_TABLE(input_state_csi_parameter_table)
  TRANSITION( 0x00, 0x17, c0_dispatch,  NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch,  NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch,  NULL )
  TRANSITION( 0x20, 0x2f, intermediate, &input_state_csi_intermediate )
  TRANSITION( 0x30, 0x39, parameter,	  NULL )
  TRANSITION( 0x3a, 0x3a, parameter,	  NULL )
  TRANSITION( 0x3b, 0x3b, parameter,	  NULL )
  TRANSITION( 0x3c, 0x3f, NULL,		  &input_state_csi_ignore )
  TRANSITION( 0x40, 0x7e, csi_dispatch, &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		  NULL )
END_TRANSITION_TABLE

BEGIN_TRANSITION_TABLE(input_state_csi_intermediate_table)
  TRANSITION( 0x00, 0x17, c0_dispatch,  NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch,  NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch,  NULL )
  TRANSITION( 0x20, 0x2f, intermediate, NULL )
  TRANSITION( 0x30, 0x3f, NULL,		  &input_state_csi_ignore )
  TRANSITION( 0x40, 0x7e, csi_dispatch, &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		  NULL )
END_TRANSITION_TABLE

/* csi_ignore state table. */
BEGIN_TRANSITION_TABLE(input_state_csi_ignore_table)
  TRANSITION( 0x00, 0x17, c0_dispatch, NULL )
  TRANSITION( 0x19, 0x19, c0_dispatch, NULL )
  TRANSITION( 0x1c, 0x1f, c0_dispatch, NULL )
  TRANSITION( 0x20, 0x3f, NULL,		 NULL )
  TRANSITION( 0x40, 0x7e, NULL,		 &input_state_ground )
  TRANSITION( 0x7f, 0xff, NULL,		 NULL )
END_TRANSITION_TABLE

/* dcs_enter state table. */
static const Transition input_state_dcs_enter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, intermediate, &input_state_dcs_intermediate },
		{ 0x30, 0x39, parameter,	  &input_state_dcs_parameter },
	{ 0x3a, 0x3a, NULL,		  &input_state_dcs_ignore },
		{ 0x3b, 0x3b, parameter,	  &input_state_dcs_parameter },
	{ 0x3c, 0x3f, intermediate, &input_state_dcs_parameter },
	//	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_parameter state table. */
static const Transition input_state_dcs_parameter_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, intermediate, &input_state_dcs_intermediate },
		{ 0x30, 0x39, parameter,	  NULL },
	{ 0x3a, 0x3a, NULL,		  &input_state_dcs_ignore },
		{ 0x3b, 0x3b, parameter,	  NULL },
	{ 0x3c, 0x3f, NULL,		  &input_state_dcs_ignore },
	//	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_intermediate state table. */
static const Transition input_state_dcs_intermediate_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,		  NULL },
	{ 0x19, 0x19, NULL,		  NULL },
	{ 0x1c, 0x1f, NULL,		  NULL },
	{ 0x20, 0x2f, intermediate, NULL },
	{ 0x30, 0x3f, NULL,		  &input_state_dcs_ignore },
	//	{ 0x40, 0x7e, input_input,	  &input_state_dcs_handler },
	{ 0x7f, 0xff, NULL,		  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_handler state table. */
static const Transition input_state_dcs_handler_table[] = {
	/* No INPUT_STATE_ANYWHERE */

  //	{ 0x00, 0x1a, input_input,  NULL },
	{ 0x1b, 0x1b, NULL,	    &input_state_dcs_escape },
	//	{ 0x1c, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* dcs_escape state table. */
static const Transition input_state_dcs_escape_table[] = {
	/* No INPUT_STATE_ANYWHERE */

  //	{ 0x00, 0x5b, input_input,	  &input_state_dcs_handler },
  //	{ 0x5c, 0x5c, input_dcs_dispatch, &input_state_ground },
  //	{ 0x5d, 0xff, input_input,	  &input_state_dcs_handler },

	{ -1, -1, NULL, NULL }
};

/* dcs_ignore state table. */
BEGIN_TRANSITION_TABLE(input_state_dcs_ignore_table)
  TRANSITION( 0x00, 0x17, NULL,	    NULL )
  TRANSITION( 0x19, 0x19, NULL,	    NULL )
  TRANSITION( 0x1c, 0x1f, NULL,	    NULL )
  TRANSITION( 0x20, 0xff, NULL,	    NULL )
END_TRANSITION_TABLE

/* osc_string state table. */
static const Transition input_state_osc_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x06, NULL,	     NULL },
	//	{ 0x07, 0x07, input_end_bel, &input_state_ground },
	{ 0x08, 0x17, NULL,	     NULL },
	{ 0x19, 0x19, NULL,	     NULL },
	{ 0x1c, 0x1f, NULL,	     NULL },
	//	{ 0x20, 0xff, input_input,   NULL },

	{ -1, -1, NULL, NULL }
};

/* apc_string state table. */
static const Transition input_state_apc_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	//	{ 0x20, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* rename_string state table. */
static const Transition input_state_rename_string_table[] = {
	INPUT_STATE_ANYWHERE,

	{ 0x00, 0x17, NULL,	    NULL },
	{ 0x19, 0x19, NULL,	    NULL },
	{ 0x1c, 0x1f, NULL,	    NULL },
	//	{ 0x20, 0xff, input_input,  NULL },

	{ -1, -1, NULL, NULL }
};

/* consume_st state table. */
BEGIN_TRANSITION_TABLE(input_state_consume_st_table)
  TRANSITION( 0x00, 0x17, NULL,	    NULL )
  TRANSITION( 0x19, 0x19, NULL,	    NULL )
  TRANSITION( 0x1c, 0x1f, NULL,	    NULL )
  TRANSITION( 0x20, 0xff, NULL,	    NULL )
END_TRANSITION_TABLE

#undef BEGIN_TRANSITION_TABLE
#undef TRANSITION
#undef END_TRANSITION_TABLE

static const State *state = &input_state_ground;

static void
parse(const char *buffer, size_t length) {
  const State *lastState = NULL;
  const Transition *transition = NULL;
  size_t offset = 0;
  
  logBytes(LOG_DEBUG, "Pseudoterminal output", buffer, length);

  while (offset < length) {
    character = buffer[offset++];

    if (lastState != state ||
	transition == NULL ||
	character < transition->first ||
	character > transition->last) {
      transition = state->transitions;
      while (transition->first != -1 && transition->last != -1) {
	if (character >= transition->first && character <= transition->last)
	  break;
	++transition;
      }
      if (transition->first == -1 || transition->last == -1) {
	logMessage(LOG_ERR, "No transition '%c'", character);
      }
    }
    lastState = state;

    if (transition->handler != NULL && !transition->handler())
      continue;

    if (transition->state != NULL) {
      if (state->exit != NULL) state->exit();
      state = transition->state;
      if (state->enter != NULL) state->enter();
    }
  }
}

ASYNC_MONITOR_CALLBACK(outputAvailable) {
  char buffer[0x80];
  ssize_t count = read(master, buffer, 0x80);
  if (count > 0) {
    parse(buffer, count);
    write(STDOUT_FILENO, buffer, count);

    return 1;
  }

  asyncDiscardHandle(outputMonitor);
  outputMonitor = NULL;

  return 0;
}

ASYNC_MONITOR_CALLBACK(inputAvailable) {
  char buffer[0x80];
  ssize_t count = read(STDIN_FILENO, buffer, 0x80);

  if (count > 0) {
    write(master, buffer, count);

    return 1;
  }

  asyncDiscardHandle(inputMonitor);
  inputMonitor = NULL;

  return 0;
}

static int
construct_Pseudoterminal(void) {
  pid_t pid = forkpty(&master, NULL, NULL, NULL);
  
  if (pid == -1) {
    return 0;
  }

  if (pid) {
    struct termios tios;
    tcgetattr(master, &tios);
    tios.c_lflag &= ~(ECHO | ECHONL);
    tcsetattr(master, TCSAFLUSH, &tios);

    getConsoleSize(&cols, &rows);

    screen = malloc(sizeof(ScreenCharacter) * cols * rows);

    {
      size_t row, col;
      for (row=0; row!=rows; ++row)
	for (col=0; col!=cols; ++col)
	  screen[row * cols + col].text = 0x20;
    }

    asyncMonitorFileInput(&outputMonitor, master, outputAvailable, NULL);
    asyncMonitorFileInput(&inputMonitor, STDIN_FILENO, inputAvailable, NULL);

    return 1;
  }

  char *const args[] = { "bc", NULL };
  execvp(args[0], args);

  return 0;
}

static void
destruct_Pseudoterminal (void) {
  asyncDiscardHandle(inputMonitor);
  inputMonitor = NULL;

  asyncDiscardHandle(outputMonitor);
  outputMonitor = NULL;

  free(screen);
  screen = NULL;
}

static void
scr_initialize (MainScreen *main) {
  initializeRealScreen(main);
  main->construct = construct_Pseudoterminal;
  main->base.describe = describe_Pseudoterminal;
  main->base.readCharacters = readCharacters_Pseudoterminal;
  main->destruct = destruct_Pseudoterminal;
}
