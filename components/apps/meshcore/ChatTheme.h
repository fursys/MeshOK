/*
 * ChatTheme.h — Shared colour palette and font set for chat UI components.
 *
 * Both ChatBubble and ChatWindow receive a ChatTheme so they stay fully
 * decoupled from the application-level colour/font macros.
 */
#pragma once

#include "lvgl.h"

/* ---------- Colours ---------- */
struct ChatColors {
    lv_color_t bg;            /* screen / messages background            */
    lv_color_t surface;       /* header / input bar background           */
    lv_color_t primary;       /* input border, keyboard item bg          */
    lv_color_t accent;        /* send button, sender name highlight      */
    lv_color_t bubble_my;     /* outgoing bubble background              */
    lv_color_t bubble_in;     /* incoming bubble background              */
    lv_color_t text;          /* primary text                            */
    lv_color_t text_dim;      /* timestamp, subtitle                     */
    lv_color_t sender;        /* sender name colour (incoming)           */
    lv_color_t reply_target;  /* @recipient colour when message is reply */
};

/* ---------- Fonts ---------- */
struct ChatFonts {
    const lv_font_t *title;    /* header title, back arrow              */
    const lv_font_t *normal;   /* message body text                     */
    const lv_font_t *small;    /* sender name, secondary labels         */
    const lv_font_t *tiny;     /* timestamp, SNR                        */
    const lv_font_t *ui_small; /* fixed-size UI icons (trash, etc.)     */
    const lv_font_t *keyboard; /* on-screen keyboard keys               */
};

/* ---------- Combined theme ---------- */
struct ChatTheme {
    ChatColors colors;
    ChatFonts  fonts;
};
