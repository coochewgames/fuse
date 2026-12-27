/* ml_bridge.c: machine-learning control bridge for Fuse
   Copyright (c) 2026

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.
*/

#include "config.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "display.h"
#include "event.h"
#include "ui/uidisplay.h"
#include "fuse.h"
#include "input.h"
#include "machine.h"
#include "memory_pages.h"
#include "ml_game_adapter.h"
#include "settings.h"
#include "snapshot.h"
#include "spectrum.h"
#include "timer/timer.h"
#include "ui/ui.h"
#include "utils.h"

#include "z80/z80.h"

#include "ml_bridge.h"

static int fuse_ml_mode = 0;
static int fuse_ml_visual_mode = 0;
static int fuse_ml_visual_pace_ms = 0;
static char *fuse_ml_socket_path = NULL;
static char *fuse_ml_reset_snapshot = NULL;
static int fuse_ml_server_fd = -1;

#ifndef WIN32

static int fuse_ml_apply_action( unsigned long action, unsigned long frames,
                                 long *reward, int *done,
                                 const char **error_text );

static int
fuse_ml_send( int fd, const char *data, size_t length )
{
  while( length ) {
    ssize_t written = write( fd, data, length );
    if( written < 0 ) {
      if( errno == EINTR ) continue;
      return 1;
    }
    data += written;
    length -= written;
  }

  return 0;
}

static int
fuse_ml_send_text( int fd, const char *text )
{
  return fuse_ml_send( fd, text, strlen( text ) );
}

/* Wait until fd is readable. While nothing arrives, keep the UI's event loop
   running so the window repaints and the OS doesn't mark Fuse as hung.
   Returns 0 when readable, -1 on error or when Fuse is exiting. */
static int
fuse_ml_wait_readable( int fd )
{
  while( !fuse_exiting ) {
    struct pollfd pfd;
    int n;

    pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
    n = poll( &pfd, 1, 20 );
    if( n > 0 ) return 0;
    if( n < 0 && errno != EINTR ) return -1;
    ui_event();
  }
  return -1;
}

static char fuse_ml_rbuf[ 8192 ];
static size_t fuse_ml_rbuf_pos = 0, fuse_ml_rbuf_len = 0;

/* Returns 1 and a byte in *c, 0 on EOF, -1 on error. */
static int
fuse_ml_read_byte( int fd, char *c )
{
  if( fuse_ml_rbuf_pos == fuse_ml_rbuf_len ) {
    ssize_t n;
    if( fuse_ml_wait_readable( fd ) ) return -1;
    do {
      n = read( fd, fuse_ml_rbuf, sizeof( fuse_ml_rbuf ) );
    } while( n < 0 && errno == EINTR );
    if( n <= 0 ) return n == 0 ? 0 : -1;
    fuse_ml_rbuf_pos = 0;
    fuse_ml_rbuf_len = n;
  }
  *c = fuse_ml_rbuf[ fuse_ml_rbuf_pos++ ];
  return 1;
}

static int
fuse_ml_read_line( int fd, char *buffer, size_t length )
{
  size_t pos = 0;

  if( !length ) return -1;

  while( 1 ) {
    char c;
    int read_result = fuse_ml_read_byte( fd, &c );

    if( read_result == 0 ) {
      if( pos == 0 ) return 0;
      break;
    } else if( read_result < 0 ) {
      return -1;
    }

    if( c == '\n' ) break;
    if( c == '\r' ) continue;

    if( pos + 1 >= length ) {
      do {
        read_result = fuse_ml_read_byte( fd, &c );
      } while( read_result == 1 && c != '\n' );
      return -2;
    }

    buffer[pos++] = c;
  }

  buffer[pos] = '\0';
  return 1;
}

static int
fuse_ml_parse_ulong( const char *text, unsigned long *value )
{
  char *endptr;
  unsigned long parsed;

  errno = 0;
  parsed = strtoul( text, &endptr, 0 );

  if( errno || endptr == text || *endptr ) return 1;

  *value = parsed;
  return 0;
}

static int
fuse_ml_key_event( input_event_type type, unsigned long key )
{
  input_event_t event;

  event.type = type;
  event.types.key.native_key = (input_key)key;
  event.types.key.spectrum_key = (input_key)key;

  return input_event( &event );
}

static int
fuse_ml_reset( void )
{
  int error;

  if( fuse_ml_reset_snapshot && *fuse_ml_reset_snapshot )
    error = snapshot_read( fuse_ml_reset_snapshot );
  else
    error = machine_reset( 1 );

  if( !error ) fuse_ml_game_resync();

  return error;
}

/* In-memory save states for search (Go-Explore etc). Slots grow on demand. */
static libspectrum_snap **fuse_ml_slots = NULL;
static size_t fuse_ml_slot_count = 0;
static size_t fuse_ml_slots_used = 0;      /* slots currently holding a state */
static size_t fuse_ml_slot_bytes = 0;      /* RAM page bytes held by all slots */
static int fuse_ml_state_overlay = 1;      /* FUSE_ML_STATE_OVERLAY=0 hides it */

static size_t
fuse_ml_snap_page_bytes( libspectrum_snap *snap )
{
  size_t i, bytes = 0;
  for( i = 0; i < 64; i++ )
    if( libspectrum_snap_pages( snap, i ) ) bytes += 0x4000;
  return bytes;
}

/* 3x5 pixel glyphs, one row per byte (bits 2..0 = left..right). */
extern libspectrum_byte display_last_border;  /* display.c */

static const char fuse_ml_font_chars[] =
  "0123456789.ABCDEFGHIJKLMNOPQRSTUVWXYZ :/-";
static const libspectrum_byte fuse_ml_font[][5] = {
  { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 3, 1, 7 },
  { 5, 5, 7, 1, 1 }, { 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 1, 1, 1 },
  { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 }, { 0, 0, 0, 0, 2 },
  { 2, 5, 7, 5, 5 }, { 6, 5, 6, 5, 6 }, { 3, 4, 4, 4, 3 }, { 6, 5, 5, 5, 6 },  /* A-D */
  { 7, 4, 6, 4, 7 }, { 7, 4, 6, 4, 4 }, { 3, 4, 5, 5, 3 }, { 5, 5, 7, 5, 5 },  /* E-H */
  { 7, 2, 2, 2, 7 }, { 1, 1, 1, 5, 2 }, { 5, 5, 6, 5, 5 }, { 4, 4, 4, 4, 7 },  /* I-L */
  { 5, 7, 7, 5, 5 }, { 6, 5, 5, 5, 5 }, { 2, 5, 5, 5, 2 }, { 6, 5, 6, 4, 4 },  /* M-P */
  { 2, 5, 5, 6, 3 }, { 6, 5, 6, 5, 5 }, { 3, 4, 2, 1, 6 }, { 7, 2, 2, 2, 2 },  /* Q-T */
  { 5, 5, 5, 5, 7 }, { 5, 5, 5, 5, 2 }, { 5, 5, 7, 7, 5 }, { 5, 5, 2, 5, 5 },  /* U-X */
  { 5, 5, 2, 2, 2 }, { 7, 1, 2, 4, 7 },                                        /* Y-Z */
  { 0, 0, 0, 0, 0 }, { 0, 2, 0, 2, 0 }, { 1, 1, 2, 4, 4 }, { 0, 0, 7, 0, 0 },  /* :/- */
};

/* Text set by the client with OVERLAY; empty means show this process's own
   save-state count. */
static char fuse_ml_overlay_text[ 72 ] = "";
static int fuse_ml_overlay_drawn_w = 0;   /* widest box drawn, for erasing */

/* Draw the overlay text in the bottom-right corner of the border, straight
   into the UI's frame buffer. GETSCREEN reads the emulated display, so the
   overlay never appears in observations or recordings. */
void
fuse_ml_draw_overlay( void )
{
  char text[ 80 ];
  int len, i, row, col, x0, y0, w, h, ink, paper;

  if( !fuse_ml_state_overlay || !fuse_ml_visual_mode ||
      machine_current->timex ) return;

  if( fuse_ml_overlay_text[ 0 ] ) {
    len = snprintf( text, sizeof( text ), "%s", fuse_ml_overlay_text );
  } else if( fuse_ml_slots_used ) {
    if( fuse_ml_slot_bytes < 1024 * 1024 )
      len = snprintf( text, sizeof( text ), "SAVES %lu %luKB",
                      (unsigned long)fuse_ml_slots_used,
                      (unsigned long)( fuse_ml_slot_bytes / 1024 ) );
    else
      len = snprintf( text, sizeof( text ), "SAVES %lu %.1fMB",
                      (unsigned long)fuse_ml_slots_used,
                      fuse_ml_slot_bytes / ( 1024.0 * 1024.0 ) );
  } else {
    len = 0;
  }
  if( len < 0 ) return;
  if( len >= (int)sizeof( text ) ) len = sizeof( text ) - 1;

  w = len ? len * 4 + 1 : 0; h = 7;
  if( w < fuse_ml_overlay_drawn_w ) w = fuse_ml_overlay_drawn_w;  /* erase old */
  if( !w ) return;
  fuse_ml_overlay_drawn_w = len ? len * 4 + 1 : 0;
  x0 = DISPLAY_ASPECT_WIDTH - w - 2;
  y0 = DISPLAY_SCREEN_HEIGHT - h - 2;
  paper = display_last_border & 0x07;
  ink = ( paper >= 4 ) ? 0 : 7;            /* dark text on light borders */

  for( row = 0; row < h; row++ )
    for( col = 0; col < w; col++ )
      uidisplay_putpixel( x0 + col, y0 + row, paper );

  x0 += w - ( len * 4 + 1 );               /* right-align the text */
  for( i = 0; i < len; i++ ) {
    const char *found = strchr( fuse_ml_font_chars, text[ i ] );
    if( !found || !text[ i ] ) continue;
    for( row = 0; row < 5; row++ ) {
      libspectrum_byte bits = fuse_ml_font[ found - fuse_ml_font_chars ][ row ];
      for( col = 0; col < 3; col++ )
        if( bits & ( 4 >> col ) )
          uidisplay_putpixel( x0 + 1 + i * 4 + col, y0 + 1 + row, ink );
    }
  }

  uidisplay_area( DISPLAY_ASPECT_WIDTH - w - 2, y0, w, h );
}

static int
fuse_ml_save_slot( unsigned long slot )
{
  if( slot >= fuse_ml_slot_count ) {
    size_t n = fuse_ml_slot_count ? fuse_ml_slot_count : 256;
    libspectrum_snap **grown;
    while( n <= slot ) n *= 2;
    grown = realloc( fuse_ml_slots, n * sizeof( *grown ) );
    if( !grown ) return 1;
    memset( grown + fuse_ml_slot_count, 0,
            ( n - fuse_ml_slot_count ) * sizeof( *grown ) );
    fuse_ml_slots = grown;
    fuse_ml_slot_count = n;
  }
  if( fuse_ml_slots[ slot ] ) {
    fuse_ml_slot_bytes -= fuse_ml_snap_page_bytes( fuse_ml_slots[ slot ] );
    libspectrum_snap_free( fuse_ml_slots[ slot ] );
  } else {
    fuse_ml_slots_used++;
  }
  fuse_ml_slots[ slot ] = libspectrum_snap_alloc();
  if( snapshot_copy_to( fuse_ml_slots[ slot ] ) ) return 1;

  /* Fuse copies all 64 RAM pages (1 MB) into every snapshot. A 48K machine
     only uses pages 5, 2 and 0, so drop the rest to keep slots at ~48 KB.
     LOADSTATE skips pages that are absent. */
  if( machine_current->machine == LIBSPECTRUM_MACHINE_48 ||
      machine_current->machine == LIBSPECTRUM_MACHINE_48_NTSC ||
      machine_current->machine == LIBSPECTRUM_MACHINE_16 ) {
    int i;
    for( i = 0; i < 64; i++ ) {
      libspectrum_byte *page;
      if( i == 0 || i == 2 || i == 5 ) continue;
      page = libspectrum_snap_pages( fuse_ml_slots[ slot ], i );
      if( page ) {
        libspectrum_free( page );
        libspectrum_snap_set_pages( fuse_ml_slots[ slot ], i, NULL );
      }
    }
  }
  fuse_ml_slot_bytes += fuse_ml_snap_page_bytes( fuse_ml_slots[ slot ] );
  return 0;
}

static int
fuse_ml_load_slot( unsigned long slot )
{
  int error;
  if( slot >= fuse_ml_slot_count || !fuse_ml_slots[ slot ] ) return 1;
  error = snapshot_copy_from( fuse_ml_slots[ slot ] );
  if( !error ) {
    fuse_ml_game_resync();
    display_refresh_all();        /* whole screen changed: repaint it all */
  }
  return error;
}

/* Diagnostics for a step that never completes a frame (seen once at the end
   of Processing Plant). Sent back to the client in the ERR line. */
static char fuse_ml_stall_text[ 160 ];
static int fuse_ml_guard_event = -1;

static void
fuse_ml_guard_fn( libspectrum_dword last_tstates GCC_UNUSED, int type GCC_UNUSED,
                  void *user_data GCC_UNUSED )
{
  /* Does nothing: it only makes z80_do_opcodes() return to the step loop */
}

static int
fuse_ml_step_frames( unsigned long frame_count )
{
  unsigned long i;
  libspectrum_dword per_frame = machine_current->timings.tstates_per_frame;

  if( fuse_ml_guard_event < 0 )
    fuse_ml_guard_event = event_register( fuse_ml_guard_fn, "ML step guard" );

  for( i = 0; i < frame_count && !fuse_exiting; i++ ) {
    libspectrum_dword current_frame = spectrum_frame_count();
    double started = timer_get_time();

    while( !fuse_exiting && spectrum_frame_count() == current_frame ) {
      /* Normally the frame event is less than a frame away. If it is not,
         run at most a frame's worth of t-states before checking again. */
      if( event_next_event > tstates + per_frame )
        event_add( tstates + per_frame, fuse_ml_guard_event );
      z80_do_opcodes();
      event_do_events();

      if( spectrum_frame_count() == current_frame &&
          timer_get_time() - started > 2.0 ) {
        snprintf( fuse_ml_stall_text, sizeof( fuse_ml_stall_text ),
                  "ERR step stalled frame=%lu tstates=%lu next_event=%lu "
                  "pc=0x%04x iff1=%d halted=%d\n",
                  (unsigned long)current_frame, (unsigned long)tstates,
                  (unsigned long)event_next_event, (unsigned)z80.pc.w, z80.iff1,
                  z80.halted );
        return 2;
      }
    }

    if( fuse_ml_visual_mode && fuse_ml_visual_pace_ms > 0 )
      timer_sleep( fuse_ml_visual_pace_ms );
  }

  return 0;
}

static int
fuse_ml_read_memory( int fd, unsigned long address, unsigned long length )
{
  static const char hex[] = "0123456789abcdef";
  char *response;
  size_t payload_length;
  unsigned long i;

  if( length > 0x10000 ) return fuse_ml_send_text( fd, "ERR length too large\n" );

  payload_length = 5 + (size_t)length * 2 + 1;
  response = libspectrum_new( char, payload_length + 1 );

  memcpy( response, "DATA ", 5 );

  for( i = 0; i < length; i++ ) {
    libspectrum_byte data = readbyte_internal( (libspectrum_word)( address + i ) );
    response[5 + i * 2] = hex[ data >> 4 ];
    response[5 + i * 2 + 1] = hex[ data & 0x0f ];
  }

  response[payload_length - 1] = '\n';
  response[payload_length] = '\0';

  if( fuse_ml_send( fd, response, payload_length ) ) {
    libspectrum_free( response );
    return 1;
  }

  libspectrum_free( response );

  return 0;
}

static int
fuse_ml_write_memory( int fd, unsigned long address, const char *hexdata )
{
  size_t hex_len = strlen( hexdata );
  unsigned long i;

  if( hex_len == 0 || hex_len % 2 != 0 )
    return fuse_ml_send_text( fd, "ERR hex data must be non-empty and even length\n" );
  if( hex_len > 0x20000 )
    return fuse_ml_send_text( fd, "ERR data too large\n" );

  for( i = 0; i < hex_len; i++ ) {
    char c = hexdata[i];
    if( !( (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ) )
      return fuse_ml_send_text( fd, "ERR invalid hex character in data\n" );
  }

  for( i = 0; i < hex_len / 2; i++ ) {
    char hi = hexdata[i * 2];
    char lo = hexdata[i * 2 + 1];
    int hi_val = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : hi - 'A' + 10;
    int lo_val = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : lo - 'A' + 10;
    writebyte_internal( (libspectrum_word)( address + i ), (libspectrum_byte)( (hi_val << 4) | lo_val ) );
  }

  return fuse_ml_send_text( fd, "OK\n" );
}

static void
fuse_ml_get_frame_dimensions( int *width, int *height )
{
  if( machine_current && machine_current->timex ) {
    *width = DISPLAY_SCREEN_WIDTH;
    *height = 2 * DISPLAY_SCREEN_HEIGHT;
  } else {
    *width = DISPLAY_ASPECT_WIDTH;
    *height = DISPLAY_SCREEN_HEIGHT;
  }
}

static int
fuse_ml_send_info( int fd )
{
  char response[96];
  int width, height;

  fuse_ml_get_frame_dimensions( &width, &height );

  snprintf( response, sizeof( response ), "INFO %u %u %d %d\n",
            (unsigned int)spectrum_frame_count(), (unsigned int)tstates,
            width, height );

  return fuse_ml_send_text( fd, response );
}

static int
fuse_ml_send_mode( int fd, const char *prefix )
{
  char response[80];

  snprintf( response, sizeof( response ), "%s %s %d\n", prefix,
            fuse_ml_visual_mode ? "VISUAL" : "HEADLESS",
            fuse_ml_visual_pace_ms );

  return fuse_ml_send_text( fd, response );
}

static int
fuse_ml_send_attrs( int fd )
{
  static const char hex[] = "0123456789abcdef";
  /* ZX Spectrum attribute table: 32*24 = 768 bytes at 0x5800 */
  static const libspectrum_word ATTR_BASE = 0x5800;
  static const int ATTR_COUNT = 768; /* 32 cols * 24 rows */

  /* "ATTRS " + 1536 hex chars + "\n" = 1543 bytes */
  char response[ 6 + 768 * 2 + 2 ];
  int i;

  memcpy( response, "ATTRS ", 6 );
  for( i = 0; i < ATTR_COUNT; i++ ) {
    libspectrum_byte b = readbyte_internal( (libspectrum_word)( ATTR_BASE + i ) );
    response[ 6 + i * 2 ]     = hex[ b >> 4 ];
    response[ 6 + i * 2 + 1 ] = hex[ b & 0x0f ];
  }
  response[ 6 + ATTR_COUNT * 2 ]     = '\n';
  response[ 6 + ATTR_COUNT * 2 + 1 ] = '\0';

  return fuse_ml_send( fd, response, 6 + ATTR_COUNT * 2 + 1 );
}

static int
fuse_ml_send_screen( int fd )
{
  static const char hex[] = "0123456789abcdef";
  char header[80];
  char chunk[4096];
  int width, height;
  int x, y;
  size_t used = 0;

  fuse_ml_get_frame_dimensions( &width, &height );

  snprintf( header, sizeof( header ), "SCREEN %d %d IDX8_HEX ",
            width, height );
  if( fuse_ml_send_text( fd, header ) ) return 1;

  for( y = 0; y < height; y++ ) {
    for( x = 0; x < width; x++ ) {
      int pixel = display_getpixel( x, y ) & 0xff;

      chunk[used++] = hex[ pixel >> 4 ];
      chunk[used++] = hex[ pixel & 0x0f ];

      if( used >= sizeof( chunk ) - 2 ) {
        if( fuse_ml_send( fd, chunk, used ) ) return 1;
        used = 0;
      }
    }
  }

  if( used && fuse_ml_send( fd, chunk, used ) ) return 1;

  return fuse_ml_send_text( fd, "\n" );
}

static int
fuse_ml_action_step( int fd, unsigned long action, unsigned long frames )
{
  long reward = 0;
  int done = 0;
  const char *error_text = NULL;
  char response[96];

  if( fuse_ml_apply_action( action, frames, &reward, &done, &error_text ) )
    return fuse_ml_send_text( fd, error_text );

  snprintf( response, sizeof( response ), "ACT %u %ld %d\n",
            (unsigned int)spectrum_frame_count(), reward, done );
  return fuse_ml_send_text( fd, response );
}

static int
fuse_ml_parse_bool( const char *text, int *value )
{
  unsigned long parsed = 0;

  if( !text || !value ) return 1;
  if( fuse_ml_parse_ulong( text, &parsed ) ) return 1;
  if( parsed > 1 ) return 1;

  *value = parsed ? 1 : 0;
  return 0;
}

static int
fuse_ml_parse_key_name( const char *text, unsigned long *key )
{
  size_t length;

  if( !text || !*text || !key ) return 1;

  if( !strcmp( text, "-" ) || !strcmp( text, "none" ) ) {
    *key = INPUT_KEY_NONE;
    return 0;
  }

  if( !strcmp( text, "space" ) ) {
    *key = INPUT_KEY_space;
    return 0;
  }

  if( !strcmp( text, "enter" ) || !strcmp( text, "return" ) ) {
    *key = INPUT_KEY_Return;
    return 0;
  }

  if( !strcmp( text, "left" ) ) {
    *key = INPUT_KEY_Left;
    return 0;
  }

  if( !strcmp( text, "right" ) ) {
    *key = INPUT_KEY_Right;
    return 0;
  }

  if( !strcmp( text, "up" ) ) {
    *key = INPUT_KEY_Up;
    return 0;
  }

  if( !strcmp( text, "down" ) ) {
    *key = INPUT_KEY_Down;
    return 0;
  }

  if( !strcmp( text, "caps" ) ) {
    *key = INPUT_KEY_Shift_L;
    return 0;
  }

  if( !strcmp( text, "symbol" ) ) {
    *key = INPUT_KEY_Control_R;
    return 0;
  }

  length = strlen( text );
  if( length == 1 ) {
    *key = (unsigned long)(unsigned char)text[0];
    return 0;
  }

  return 1;
}

static int
fuse_ml_parse_key_chord( const char *text, unsigned long *keys,
                         size_t max_keys, size_t *key_count )
{
  const char *cursor;
  size_t count = 0;

  if( !text || !keys || !key_count ) return 1;

  if( !*text || !strcmp( text, "-" ) || !strcmp( text, "0" ) ||
      !strcmp( text, "none" ) ) {
    *key_count = 0;
    return 0;
  }

  cursor = text;

  while( *cursor ) {
    const char *sep = strchr( cursor, '+' );
    size_t token_length = sep ? (size_t)( sep - cursor ) : strlen( cursor );
    char token[32];
    unsigned long key = INPUT_KEY_NONE;

    if( !token_length || token_length >= sizeof( token ) ) return 1;

    memcpy( token, cursor, token_length );
    token[token_length] = '\0';

    if( fuse_ml_parse_key_name( token, &key ) ) return 1;

    if( key != INPUT_KEY_NONE ) {
      if( count >= max_keys ) return 1;
      keys[count++] = key;
    }

    if( !sep ) break;
    cursor = sep + 1;
  }

  *key_count = count;
  return 0;
}

static int
fuse_ml_apply_keys( const unsigned long *action_keys, size_t action_key_count,
                    unsigned long frames, long *reward, int *done,
                    const char **error_text, int require_game_adapter )
{
  unsigned long pressed_keys[ FUSE_ML_GAME_MAX_KEYS_PER_ACTION ];
  size_t pressed_count = 0;
  size_t i;
  int release_failed = 0;
  int step_error;

  if( reward ) *reward = 0;
  if( done ) *done = 0;
  if( error_text ) *error_text = "ERR action failed\n";

  if( require_game_adapter && !fuse_ml_game_enabled() ) {
    if( error_text ) *error_text = "ERR game adapter disabled\n";
    return 1;
  }

  for( i = 0; i < action_key_count; i++ ) {
    unsigned long key = action_keys[i];

    if( !key ) continue;

    if( fuse_ml_key_event( INPUT_EVENT_KEYPRESS, key ) ) {
      size_t j;

      for( j = pressed_count; j > 0; j-- )
        fuse_ml_key_event( INPUT_EVENT_KEYRELEASE, pressed_keys[j - 1] );

      if( error_text ) *error_text = "ERR key event failed\n";
      return 1;
    }

    pressed_keys[pressed_count++] = key;
  }

  if( ( step_error = fuse_ml_step_frames( frames ) ) ) {
    for( i = pressed_count; i > 0; i-- )
      fuse_ml_key_event( INPUT_EVENT_KEYRELEASE, pressed_keys[i - 1] );
    if( error_text )
      *error_text = step_error == 2 ? fuse_ml_stall_text : "ERR step failed\n";
    return 1;
  }

  for( i = pressed_count; i > 0; i-- ) {
    if( fuse_ml_key_event( INPUT_EVENT_KEYRELEASE, pressed_keys[i - 1] ) )
      release_failed = 1;
  }

  if( release_failed ) {
    if( error_text ) *error_text = "ERR key release failed\n";
    return 1;
  }

  if( fuse_ml_game_enabled() ) {
    if( fuse_ml_game_evaluate( reward, done ) ) {
      if( error_text ) *error_text = "ERR game evaluate failed\n";
      return 1;
    }
  } else {
    if( reward ) *reward = 0;
    if( done ) *done = 0;
  }

  return 0;
}

static int
fuse_ml_apply_action( unsigned long action, unsigned long frames,
                      long *reward, int *done, const char **error_text )
{
  unsigned long action_keys[ FUSE_ML_GAME_MAX_KEYS_PER_ACTION ];
  size_t action_key_count = 0;

  if( reward ) *reward = 0;
  if( done ) *done = 0;
  if( error_text ) *error_text = "ERR action failed\n";

  if( !fuse_ml_game_enabled() ) {
    if( error_text ) *error_text = "ERR game adapter disabled\n";
    return 1;
  }

  if( fuse_ml_game_get_action_keys( action, action_keys,
                                    ARRAY_SIZE( action_keys ),
                                    &action_key_count ) ) {
    if( error_text ) *error_text = "ERR invalid action\n";
    return 1;
  }

  return fuse_ml_apply_keys( action_keys, action_key_count, frames,
                             reward, done, error_text, 1 );
}

static int
fuse_ml_episode_step( int fd, unsigned long action, unsigned long frames,
                      int auto_reset )
{
  long reward = 0;
  int done = 0;
  int reset_performed = 0;
  int width, height;
  const char *error_text = NULL;
  char response[160];

  if( fuse_ml_apply_action( action, frames, &reward, &done, &error_text ) )
    return fuse_ml_send_text( fd, error_text );

  if( done && auto_reset ) {
    if( fuse_ml_reset() ) return fuse_ml_send_text( fd, "ERR reset failed\n" );
    reset_performed = 1;
  }

  fuse_ml_get_frame_dimensions( &width, &height );

  snprintf( response, sizeof( response ), "EPISODE %u %u %d %d %ld %d %d\n",
            (unsigned int)spectrum_frame_count(), (unsigned int)tstates,
            width, height, reward, done, reset_performed );
  return fuse_ml_send_text( fd, response );
}

static int
fuse_ml_episode_step_keys( int fd, const unsigned long *keys, size_t key_count,
                           unsigned long frames, int auto_reset )
{
  long reward = 0;
  int done = 0;
  int reset_performed = 0;
  int width, height;
  const char *error_text = NULL;
  char response[160];

  if( fuse_ml_apply_keys( keys, key_count, frames, &reward, &done,
                          &error_text, 0 ) )
    return fuse_ml_send_text( fd, error_text );

  if( done && auto_reset ) {
    if( fuse_ml_reset() ) return fuse_ml_send_text( fd, "ERR reset failed\n" );
    reset_performed = 1;
  }

  fuse_ml_get_frame_dimensions( &width, &height );

  snprintf( response, sizeof( response ), "EPISODE %u %u %d %d %ld %d %d\n",
            (unsigned int)spectrum_frame_count(), (unsigned int)tstates,
            width, height, reward, done, reset_performed );
  return fuse_ml_send_text( fd, response );
}

static int
fuse_ml_step_attrs( int fd, const unsigned long *keys, size_t key_count,
                    unsigned long frames )
{
  static const char hex[] = "0123456789abcdef";
  static const libspectrum_word ATTR_BASE = 0x5800;
  static const int ATTR_COUNT = 768;
  const char *error_text = NULL;

  /* "OBS " + 10 (frame_count) + " " + 1536 hex + "\n" = ~1549 bytes */
  char response[ 4 + 10 + 1 + 768 * 2 + 2 ];
  int prefix_len;
  int i;

  if( fuse_ml_apply_keys( keys, key_count, frames, NULL, NULL,
                          &error_text, 0 ) )
    return fuse_ml_send_text( fd, error_text ? error_text : "ERR step failed\n" );

  prefix_len = snprintf( response, sizeof( response ), "OBS %u ",
                         (unsigned int)spectrum_frame_count() );
  if( prefix_len < 0 || prefix_len >= (int)sizeof( response ) )
    return fuse_ml_send_text( fd, "ERR response buffer overflow\n" );

  for( i = 0; i < ATTR_COUNT; i++ ) {
    libspectrum_byte b = readbyte_internal( (libspectrum_word)( ATTR_BASE + i ) );
    response[ prefix_len + i * 2 ]     = hex[ b >> 4 ];
    response[ prefix_len + i * 2 + 1 ] = hex[ b & 0x0f ];
  }
  response[ prefix_len + ATTR_COUNT * 2 ]     = '\n';
  response[ prefix_len + ATTR_COUNT * 2 + 1 ] = '\0';

  return fuse_ml_send( fd, response, prefix_len + ATTR_COUNT * 2 + 1 );
}

static int
fuse_ml_handle_command( int fd, char *line, int *disconnect )
{
  char *command, *arg1, *arg2, *arg3, *extra;

  if( !strncmp( line, "OVERLAY", 7 ) && ( !line[7] || line[7] == ' ' ) ) {
    const char *src = line + 7;
    size_t n = 0;
    while( *src == ' ' ) src++;
    while( *src && n + 1 < sizeof( fuse_ml_overlay_text ) ) {
      char c = *src++;
      if( c >= 'a' && c <= 'z' ) c -= 'a' - 'A';
      fuse_ml_overlay_text[ n++ ] = c;
    }
    fuse_ml_overlay_text[ n ] = '\0';
    if( fuse_ml_visual_mode ) {      /* show it now, even between steps */
      fuse_ml_draw_overlay();
      uidisplay_frame_end();
    }
    return fuse_ml_send_text( fd, "OK\n" );
  }

  command = strtok( line, " \t" );
  arg1 = strtok( NULL, " \t" );
  arg2 = strtok( NULL, " \t" );
  arg3 = strtok( NULL, " \t" );
  extra = strtok( NULL, " \t" );

  if( !command ) return 0;

  if( !strcmp( command, "PING" ) ) {
    return fuse_ml_send_text( fd, "OK PONG\n" );
  } else if( !strcmp( command, "RESET" ) ) {
    if( arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: RESET\n" );
    if( fuse_ml_reset() ) return fuse_ml_send_text( fd, "ERR reset failed\n" );
    return fuse_ml_send_text( fd, "OK\n" );
  } else if( !strcmp( command, "KEYDOWN" ) || !strcmp( command, "KEYUP" ) ) {
    unsigned long key;
    input_event_type type =
      !strcmp( command, "KEYDOWN" ) ? INPUT_EVENT_KEYPRESS : INPUT_EVENT_KEYRELEASE;

    if( !arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: KEYDOWN|KEYUP <key>\n" );
    if( fuse_ml_parse_ulong( arg1, &key ) ) return fuse_ml_send_text( fd, "ERR invalid key\n" );
    if( fuse_ml_key_event( type, key ) ) return fuse_ml_send_text( fd, "ERR key event failed\n" );
    return fuse_ml_send_text( fd, "OK\n" );
  } else if( !strcmp( command, "STEP" ) ) {
    unsigned long frames;
    char response[80];

    if( !arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: STEP <frames>\n" );
    if( fuse_ml_parse_ulong( arg1, &frames ) ) return fuse_ml_send_text( fd, "ERR invalid frame count\n" );
    if( fuse_ml_step_frames( frames ) ) return fuse_ml_send_text( fd, "ERR step failed\n" );

    snprintf( response, sizeof( response ), "OK %u\n",
              (unsigned int)spectrum_frame_count() );
    return fuse_ml_send_text( fd, response );
  } else if( !strcmp( command, "READ" ) ) {
    unsigned long address, length;

    if( !arg1 || !arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: READ <addr> <len>\n" );
    if( fuse_ml_parse_ulong( arg1, &address ) ||
        fuse_ml_parse_ulong( arg2, &length ) )
      return fuse_ml_send_text( fd, "ERR invalid address or length\n" );

    return fuse_ml_read_memory( fd, address, length );
  } else if( !strcmp( command, "WRITE" ) ) {
    unsigned long address;

    if( !arg1 || !arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: WRITE <addr> <hexdata>\n" );
    if( fuse_ml_parse_ulong( arg1, &address ) )
      return fuse_ml_send_text( fd, "ERR invalid address\n" );

    return fuse_ml_write_memory( fd, address, arg2 );
  } else if( !strcmp( command, "GETINFO" ) ) {
    if( arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: GETINFO\n" );
    return fuse_ml_send_info( fd );
  } else if( !strcmp( command, "GETSCREEN" ) ) {
    if( arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: GETSCREEN\n" );
    return fuse_ml_send_screen( fd );
  } else if( !strcmp( command, "MODE" ) ) {
    if( !arg1 ) return fuse_ml_send_mode( fd, "MODE" );

    if( !strcmp( arg1, "HEADLESS" ) ) {
      if( arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: MODE HEADLESS\n" );
      fuse_ml_visual_mode = 0;
      fuse_ml_visual_pace_ms = 0;
      return fuse_ml_send_mode( fd, "OK MODE" );
    }

    if( !strcmp( arg1, "VISUAL" ) ) {
      unsigned long pace = 0;

      if( arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: MODE VISUAL [pace_ms]\n" );
      if( arg2 && fuse_ml_parse_ulong( arg2, &pace ) )
        return fuse_ml_send_text( fd, "ERR invalid pace\n" );
      if( pace > 10000 )
        return fuse_ml_send_text( fd, "ERR pace too large\n" );

      fuse_ml_visual_mode = 1;
      fuse_ml_visual_pace_ms = (int)pace;
      return fuse_ml_send_mode( fd, "OK MODE" );
    }

    return fuse_ml_send_text( fd, "ERR mode must be HEADLESS or VISUAL\n" );
  } else if( !strcmp( command, "GAME" ) ) {
    char response[128];

    if( arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: GAME\n" );
    if( fuse_ml_game_info( response, sizeof( response ) ) )
      return fuse_ml_send_text( fd, "ERR game info unavailable\n" );
    return fuse_ml_send_text( fd, response );
  } else if( !strcmp( command, "ACT" ) ) {
    unsigned long action, frames;

    if( !arg1 || !arg2 || arg3 || extra )
      return fuse_ml_send_text( fd, "ERR usage: ACT <action> <frames>\n" );
    if( fuse_ml_parse_ulong( arg1, &action ) ||
        fuse_ml_parse_ulong( arg2, &frames ) )
      return fuse_ml_send_text( fd, "ERR invalid action or frame count\n" );

    return fuse_ml_action_step( fd, action, frames );
  } else if( !strcmp( command, "EPISODE_STEP" ) ) {
    unsigned long action, frames;
    int auto_reset = 0;

    if( !arg1 || !arg2 || extra )
      return fuse_ml_send_text( fd, "ERR usage: EPISODE_STEP <action> <frames> [auto_reset_0_or_1]\n" );
    if( fuse_ml_parse_ulong( arg1, &action ) ||
        fuse_ml_parse_ulong( arg2, &frames ) )
      return fuse_ml_send_text( fd, "ERR invalid action or frame count\n" );
    if( arg3 && fuse_ml_parse_bool( arg3, &auto_reset ) )
      return fuse_ml_send_text( fd, "ERR invalid auto_reset value\n" );

    return fuse_ml_episode_step( fd, action, frames, auto_reset );
  } else if( !strcmp( command, "EPISODE_STEP_KEYS" ) ) {
    unsigned long keys[ FUSE_ML_GAME_MAX_KEYS_PER_ACTION ];
    size_t key_count = 0;
    unsigned long frames;
    int auto_reset = 0;

    if( !arg1 || !arg2 || extra )
      return fuse_ml_send_text( fd, "ERR usage: EPISODE_STEP_KEYS <key_chord> <frames> [auto_reset_0_or_1]\n" );
    if( fuse_ml_parse_key_chord( arg1, keys, ARRAY_SIZE( keys ), &key_count ) )
      return fuse_ml_send_text( fd, "ERR invalid key chord\n" );
    if( fuse_ml_parse_ulong( arg2, &frames ) )
      return fuse_ml_send_text( fd, "ERR invalid frame count\n" );
    if( arg3 && fuse_ml_parse_bool( arg3, &auto_reset ) )
      return fuse_ml_send_text( fd, "ERR invalid auto_reset value\n" );

    return fuse_ml_episode_step_keys( fd, keys, key_count, frames, auto_reset );
  } else if( !strcmp( command, "GETATTRS" ) ) {
    if( arg1 || arg2 || arg3 || extra ) return fuse_ml_send_text( fd, "ERR usage: GETATTRS\n" );
    return fuse_ml_send_attrs( fd );
  } else if( !strcmp( command, "STEP_ATTRS" ) ) {
    unsigned long keys[ FUSE_ML_GAME_MAX_KEYS_PER_ACTION ];
    size_t key_count = 0;
    unsigned long frames;

    if( !arg1 || !arg2 || arg3 || extra )
      return fuse_ml_send_text( fd, "ERR usage: STEP_ATTRS <key_chord> <frames>\n" );
    if( fuse_ml_parse_key_chord( arg1, keys, ARRAY_SIZE( keys ), &key_count ) )
      return fuse_ml_send_text( fd, "ERR invalid key chord\n" );
    if( fuse_ml_parse_ulong( arg2, &frames ) )
      return fuse_ml_send_text( fd, "ERR invalid frame count\n" );

    return fuse_ml_step_attrs( fd, keys, key_count, frames );
  } else if( !strcmp( command, "STATEINFO" ) ) {
    char response[ 64 ];
    snprintf( response, sizeof( response ), "STATES %lu %lu\n",
              (unsigned long)fuse_ml_slots_used,
              (unsigned long)fuse_ml_slot_bytes );
    return fuse_ml_send_text( fd, response );
  } else if( !strcmp( command, "CLEARSTATES" ) ) {
    size_t i;
    for( i = 0; i < fuse_ml_slot_count; i++ )
      if( fuse_ml_slots[ i ] ) {
        libspectrum_snap_free( fuse_ml_slots[ i ] );
        fuse_ml_slots[ i ] = NULL;
      }
    fuse_ml_slots_used = 0;
    fuse_ml_slot_bytes = 0;
    display_refresh_all();
    return fuse_ml_send_text( fd, "OK\n" );
  } else if( !strcmp( command, "SAVESTATE" ) || !strcmp( command, "LOADSTATE" ) ) {
    unsigned long slot;
    int saving = !strcmp( command, "SAVESTATE" );
    if( !arg1 || arg2 || arg3 || extra || fuse_ml_parse_ulong( arg1, &slot ) )
      return fuse_ml_send_text( fd, "ERR usage: SAVESTATE|LOADSTATE <slot>\n" );
    if( saving ? fuse_ml_save_slot( slot ) : fuse_ml_load_slot( slot ) )
      return fuse_ml_send_text( fd, "ERR state slot failed\n" );
    return fuse_ml_send_text( fd, "OK\n" );
  } else if( !strcmp( command, "SNAPWRITE" ) ) {
    /* Save the current machine state to a snapshot file (format from the
       extension, e.g. .szx), e.g. to play a cavern by hand in normal Fuse. */
    if( !arg1 || arg2 || arg3 || extra )
      return fuse_ml_send_text( fd, "ERR usage: SNAPWRITE <file>\n" );
    if( snapshot_write( arg1 ) )
      return fuse_ml_send_text( fd, "ERR snapshot write failed\n" );
    return fuse_ml_send_text( fd, "OK\n" );
  } else if( !strcmp( command, "QUIT" ) ) {
    fuse_exiting = 1;
    *disconnect = 1;
    return fuse_ml_send_text( fd, "OK\n" );
  }

  return fuse_ml_send_text( fd, "ERR unknown command\n" );
}

/* AppKit/GDK catch SIGTERM and then do nothing with it, so `kill` could not
   stop a bridge process. Set the exit flag ourselves; the wait loop notices
   within 20 ms. SIGINT is left alone so Ctrl-C on a client script leaves
   Fuse running. */
static void
fuse_ml_signal_exit( int sig GCC_UNUSED )
{
  fuse_exiting = 1;
}

int
fuse_ml_init_socket( void )
{
  struct sockaddr_un addr;
  struct sigaction sa;

  if( !fuse_ml_mode ) return 0;

  memset( &sa, 0, sizeof( sa ) );
  sa.sa_handler = fuse_ml_signal_exit;
  sigemptyset( &sa.sa_mask );
  sigaction( SIGTERM, &sa, NULL );
  sigaction( SIGHUP, &sa, NULL );

  fuse_ml_server_fd = socket( AF_UNIX, SOCK_STREAM, 0 );
  if( fuse_ml_server_fd < 0 ) {
    ui_error( UI_ERROR_ERROR, "ML bridge failed to create socket: %s",
              strerror( errno ) );
    return 1;
  }

  memset( &addr, 0, sizeof( addr ) );
  addr.sun_family = AF_UNIX;

  if( strlen( fuse_ml_socket_path ) >= sizeof( addr.sun_path ) ) {
    ui_error( UI_ERROR_ERROR, "ML bridge socket path too long: %s",
              fuse_ml_socket_path );
    close( fuse_ml_server_fd );
    fuse_ml_server_fd = -1;
    return 1;
  }

  strcpy( addr.sun_path, fuse_ml_socket_path );

  unlink( fuse_ml_socket_path );

  if( bind( fuse_ml_server_fd, (struct sockaddr*)&addr, sizeof( addr ) ) ) {
    ui_error( UI_ERROR_ERROR, "ML bridge bind failed for %s: %s",
              fuse_ml_socket_path, strerror( errno ) );
    close( fuse_ml_server_fd );
    fuse_ml_server_fd = -1;
    return 1;
  }

  if( listen( fuse_ml_server_fd, 1 ) ) {
    ui_error( UI_ERROR_ERROR, "ML bridge listen failed for %s: %s",
              fuse_ml_socket_path, strerror( errno ) );
    close( fuse_ml_server_fd );
    fuse_ml_server_fd = -1;
    unlink( fuse_ml_socket_path );
    return 1;
  }

  ui_error( UI_ERROR_INFO, "ML bridge listening on %s", fuse_ml_socket_path );

  return 0;
}

int
fuse_ml_loop( void )
{
  if( !fuse_ml_mode ) return 0;

  fuse_ml_game_resync();

  while( !fuse_exiting ) {
    int client_fd;

    if( fuse_ml_wait_readable( fuse_ml_server_fd ) ) break;
    client_fd = accept( fuse_ml_server_fd, NULL, NULL );
    fuse_ml_rbuf_pos = fuse_ml_rbuf_len = 0;

    if( client_fd < 0 ) {
      if( errno == EINTR ) continue;
      ui_error( UI_ERROR_ERROR, "ML bridge accept failed: %s", strerror( errno ) );
      return 1;
    }

    if( fuse_ml_send_text( client_fd, "OK READY\n" ) ) {
      close( client_fd );
      continue;
    }

    while( !fuse_exiting ) {
      char line[1024];
      int read_status = fuse_ml_read_line( client_fd, line, sizeof( line ) );
      int disconnect = 0;

      if( read_status == 0 ) break;
      if( read_status == -2 ) {
        if( fuse_ml_send_text( client_fd, "ERR command too long\n" ) ) break;
        continue;
      }
      if( read_status < 0 ) break;
      if( !line[0] ) continue;

      if( fuse_ml_handle_command( client_fd, line, &disconnect ) ) break;
      if( disconnect ) break;
    }

    close( client_fd );
  }

  return 0;
}

void
fuse_ml_shutdown( void )
{
  if( fuse_ml_server_fd >= 0 ) {
    close( fuse_ml_server_fd );
    fuse_ml_server_fd = -1;
  }

  if( fuse_ml_socket_path ) {
    unlink( fuse_ml_socket_path );
    libspectrum_free( fuse_ml_socket_path );
    fuse_ml_socket_path = NULL;
  }

  if( fuse_ml_reset_snapshot ) {
    libspectrum_free( fuse_ml_reset_snapshot );
    fuse_ml_reset_snapshot = NULL;
  }

  fuse_ml_game_shutdown();
}

#else

int
fuse_ml_init_socket( void )
{
  if( fuse_ml_mode ) {
    ui_error( UI_ERROR_ERROR, "ML bridge mode is unsupported on this platform" );
    return 1;
  }

  return 0;
}

int
fuse_ml_loop( void )
{
  return 0;
}

void
fuse_ml_shutdown( void )
{
  fuse_ml_game_shutdown();
}

#endif

int
fuse_ml_configure_from_env( void )
{
  const char *mode = getenv( "FUSE_ML_MODE" );
  const char *visual = getenv( "FUSE_ML_VISUAL" );
  const char *visual_pace = getenv( "FUSE_ML_VISUAL_PACE_MS" );
  const char *socket_path = getenv( "FUSE_ML_SOCKET" );
  const char *reset_snapshot = getenv( "FUSE_ML_RESET_SNAPSHOT" );
  const char *state_overlay = getenv( "FUSE_ML_STATE_OVERLAY" );
  unsigned long parsed_pace = 0;

  if( !mode || !*mode || !strcmp( mode, "0" ) ) return 0;

  if( state_overlay && !strcmp( state_overlay, "0" ) ) fuse_ml_state_overlay = 0;

  fuse_ml_mode = 1;

  if( visual && *visual && strcmp( visual, "0" ) )
    fuse_ml_visual_mode = 1;

  if( visual_pace && *visual_pace &&
      !fuse_ml_parse_ulong( visual_pace, &parsed_pace ) &&
      parsed_pace <= 10000 ) {
    fuse_ml_visual_pace_ms = (int)parsed_pace;
  }

  if( !fuse_ml_visual_mode )
    fuse_ml_visual_pace_ms = 0;

  if( socket_path && *socket_path ) {
    fuse_ml_socket_path = utils_safe_strdup( socket_path );
  } else {
    fuse_ml_socket_path = utils_safe_strdup( "/tmp/fuse-ml.sock" );
  }

  if( reset_snapshot && *reset_snapshot )
    fuse_ml_reset_snapshot = utils_safe_strdup( reset_snapshot );

  if( fuse_ml_game_configure_from_env() ) return 1;

  settings_current.sound = 0;
  settings_current.sound_load = 0;
  settings_current.gdbserver_enable = 0;

  return 0;
}

int
fuse_ml_mode_enabled( void )
{
  return fuse_ml_mode;
}

int
fuse_ml_visual_mode_enabled( void )
{
  return fuse_ml_visual_mode;
}
