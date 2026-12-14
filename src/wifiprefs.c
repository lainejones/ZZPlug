/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Laine Jones */
/*
 * wifiprefs.c - ZZWiFi: the WiFi networks ZZPlug may join, and their keys.
 *
 *  - the networks around, from the running ZZPlug's last scan; Scan looks again
 *  - pick one (or type a hidden network's name), type its passphrase (shown
 *    as stars), Save (ENV: and ENVARC:) or Use (ENV: only); Forget drops it
 *  - opens with what is saved: those networks are marked "saved"
 *  - Save and Use tell the running ZZPlug, which joins the network at once
 *
 * The passphrase is never stored: ZZWiFi works out the WPA2 key from it
 * (PBKDF2, wpa.c) and keeps only that, in ENV:ZZPlug.wifi, a line per
 * network:   psk <64 hex digits> <TAB> name   or   open <TAB> name
 * The key is still enough to join that network: keep the file private.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <exec/types.h>
#include <exec/lists.h>
#include <exec/nodes.h>
#include <exec/memory.h>
#include <intuition/intuition.h>
#include <intuition/sghooks.h>
#include <libraries/gadtools.h>
#include <graphics/text.h>
#include <utility/hooks.h>
#include <dos/dos.h>
#include <devices/timer.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include "amigui.h"
#include "wpa.h"
#include "zzpmsg.h"

static const char ver[] = "$VER: ZZWiFi 0.1 (14.12.2026)";

struct IntuitionBase *IntuitionBase;
struct GfxBase *GfxBase;
struct Library *GadToolsBase;

#define FILE_NAME  "ZZPlug.wifi"
#define MAXNET     16
#define MAXSCAN    40
#define BUFLEN     8192

enum { G_ADAPTER, G_LIST, G_SCAN, G_FORGET, G_NAME, G_PASS, G_STATUS, G_COUNT };

/* the saved networks, as they will be written */
struct net { char ssid[33]; int open; uint8_t pmk[32]; };
static struct net nets[MAXNET];
static int nnets, changed;

/* the last scan */
struct seen { int signal, channel, sec; char ssid[33]; };
static struct seen scan[MAXSCAN];
static int nscan;
static struct List lvlist;
static struct Node lvnode[MAXSCAN];
static char lvtext[MAXSCAN][72];

static char adaptertext[80], statustext[100];
static struct MsgPort *reply;
static char *buf;
static int scanning;

/* ---- the passphrase field: stars on screen, the text kept here ---------------- */

static char secret[64];
static int slen;

static ULONG pass_hook(struct Hook *h __asm("a0"), struct SGWork *sgw __asm("a2"), ULONG *msg __asm("a1"))
{
    int pos, i;
    (void)h;
    if (*msg != SGH_KEY) return 0;
    switch (sgw->EditOp) {
    case EO_INSERTCHAR:
        pos = sgw->BufferPos - 1;
        if (pos < 0 || slen >= 63) { sgw->Actions &= ~SGA_USE; break; }
        memmove(secret + pos + 1, secret + pos, (size_t)(slen - pos));
        secret[pos] = (char)sgw->Code;
        slen++;
        break;
    case EO_REPLACECHAR:
        pos = sgw->BufferPos - 1;
        if (pos < 0 || pos > slen || pos >= 63) { sgw->Actions &= ~SGA_USE; break; }
        secret[pos] = (char)sgw->Code;
        if (pos == slen) slen++;
        break;
    case EO_DELBACKWARD:
    case EO_DELFORWARD:
        pos = sgw->BufferPos;
        if (pos < slen) { memmove(secret + pos, secret + pos + 1, (size_t)(slen - pos - 1)); slen--; }
        break;
    case EO_MOVECURSOR: case EO_NOOP: case EO_ENTER: case EO_BADFORMAT:
        break;
    default:                                    /* clear, undo, paste...: start again */
        sgw->NumChars = 0;
        sgw->BufferPos = 0;
        slen = 0;
        break;
    }
    secret[slen] = 0;
    if (sgw->NumChars != slen) { sgw->NumChars = slen; if (sgw->BufferPos > slen) sgw->BufferPos = slen; }
    for (i = 0; i < sgw->NumChars; i++) sgw->WorkBuffer[i] = '*';
    sgw->WorkBuffer[sgw->NumChars] = 0;
    sgw->Actions |= SGA_REDISPLAY;
    return ~0UL;
}

static struct Hook passhook = { { NULL, NULL }, (ULONG (*)())pass_hook, NULL, NULL };

static void wipe(void) { memset(secret, 0, sizeof(secret)); slen = 0; }

/* ---- the file ---------------------------------------------------------------- */

static int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static void load(void)
{
    char *p = buf, *e;
    nnets = 0;
    if (amg_env_read(FILE_NAME, buf, BUFLEN) < 0) return;
    while (*p && nnets < MAXNET) {
        struct net *n = &nets[nnets];
        char *tab;
        e = strchr(p, '\n');
        if (e) *e = 0;
        memset(n, 0, sizeof(*n));
        tab = strchr(p, '\t');
        if (tab && *p != '#') {
            int ok = 0, i;
            if (!strncmp(p, "open", 4)) { n->open = 1; ok = 1; }
            else if (!strncmp(p, "psk ", 4) && tab - p == 4 + 64) {
                ok = 1;
                for (i = 0; i < 32; i++) {
                    int a = hexval(p[4 + i * 2]), b = hexval(p[5 + i * 2]);
                    if (a < 0 || b < 0) ok = 0;
                    n->pmk[i] = (uint8_t)(a * 16 + b);
                }
            }
            strncpy(n->ssid, tab + 1, 32);
            if (ok && n->ssid[0]) nnets++;
        }
        if (!e) break;
        p = e + 1;
    }
    memset(buf, 0, BUFLEN);
}

static int save(int keep)
{
    int i, k, len = 0, ok;
    len += sprintf(buf + len, "# ZZPlug WiFi networks (ZZWiFi). The keys join these networks: keep this file private.\n");
    for (i = 0; i < nnets; i++) {
        if (nets[i].open) len += sprintf(buf + len, "open\t%s\n", nets[i].ssid);
        else {
            len += sprintf(buf + len, "psk ");
            for (k = 0; k < 32; k++) len += sprintf(buf + len, "%02x", nets[i].pmk[k]);
            len += sprintf(buf + len, "\t%s\n", nets[i].ssid);
        }
    }
    ok = amg_env_write(FILE_NAME, buf, (ULONG)len, keep);
    memset(buf, 0, BUFLEN);
    return ok;
}

static int find_net(const char *ssid)
{
    int i;
    for (i = 0; i < nnets; i++) if (!strcmp(nets[i].ssid, ssid)) return i;
    return -1;
}

/* ---- ZZPlug ------------------------------------------------------------------ */

static int ask(LONG arg)
{
    struct zzp_msg m;
    struct MsgPort *p;
    memset(&m, 0, sizeof(m));
    m.m.mn_Node.ln_Type = NT_MESSAGE;
    m.m.mn_ReplyPort = reply;
    m.m.mn_Length = sizeof(m);
    m.cmd = ZZP_MSG_WIFI; m.arg = arg; m.buf = buf; m.buflen = BUFLEN;
    buf[0] = 0;
    Forbid();
    p = FindPort((STRPTR)"ZZPlug");
    if (p) PutMsg(p, &m.m);
    Permit();
    if (!p) return -2;
    WaitPort(reply);
    GetMsg(reply);
    return m.rc;
}

static void sec_text(int sec, char *out)
{
    out[0] = 0;
    if (!(sec & 0x07)) { strcpy(out, "open"); return; }
    if (sec & 0x01) { strcpy(out, "WEP"); return; }
    if ((sec & 0x04) && (sec & 0x20)) strcpy(out, (sec & 0x08) ? "WPA2/WPA3" : "WPA3");
    else if (sec & 0x04) strcpy(out, (sec & 0x02) ? "WPA/WPA2" : "WPA2");
    else strcpy(out, "WPA");
    if ((sec & 0x10) && !(sec & 0x28)) strcat(out, "-Ent");
}

/* read the scan list (arg 2) into scan[] and the listview's lines */
static void read_scan(void)
{
    char *p = buf, *e, sec[24];
    int r = ask(2);
    nscan = 0;
    if (r == -2) { strcpy(adaptertext, "ZZPlug is not running"); return; }
    while (*p) {
        e = strchr(p, '\n');
        if (e) *e = 0;
        if (!strncmp(p, "adapter\t", 8)) {
            char *n = p + 8, *mac = strchr(n, '\t'), *st;
            if (mac) { *mac++ = 0; st = strchr(mac, '\t'); if (st) *st++ = 0; else st = "";
                       sprintf(adaptertext, "%.22s: %.40s", n, st); }
        } else if (nscan < MAXSCAN) {
            struct seen *s = &scan[nscan];
            char *t1 = strchr(p, '\t'), *t2, *t3, *t4;
            if (t1 && (t2 = strchr(t1 + 1, '\t')) && (t3 = strchr(t2 + 1, '\t')) && (t4 = strchr(t3 + 1, '\t'))) {
                s->signal = atoi(p); s->channel = atoi(t1 + 1); s->sec = atoi(t2 + 1);
                strncpy(s->ssid, t4 + 1, 32); s->ssid[32] = 0;
                nscan++;
            }
        }
        if (!e) break;
        p = e + 1;
    }
    if (r == -1 && !adaptertext[0]) strcpy(adaptertext, "no WiFi adapter ready");
    (void)sec;
}

static void make_lines(void)
{
    int i;
    char sec[24];
    lvlist.lh_Head = (struct Node *)&lvlist.lh_Tail;
    lvlist.lh_Tail = NULL;
    lvlist.lh_TailPred = (struct Node *)&lvlist.lh_Head;
    for (i = 0; i < nscan; i++) {
        sec_text(scan[i].sec, sec);
        sprintf(lvtext[i], "%3d%% %2d %-9s %-32s%s", scan[i].signal, scan[i].channel, sec,
                scan[i].ssid[0] ? scan[i].ssid : "(hidden)", find_net(scan[i].ssid) >= 0 && scan[i].ssid[0] ? " saved" : "");
        lvnode[i].ln_Name = lvtext[i];
        AddTail(&lvlist, &lvnode[i]);
    }
}

/* ---- the window ---------------------------------------------------------------- */

static AmgPage pg;
static struct TextAttr topaz8 = { (STRPTR)"topaz.font", 8, 0, 0 };

static void set_text(int g, const char *s)
{
    GT_SetGadgetAttrs(pg.g[g], pg.win, NULL, GTTX_Text, (ULONG)s, TAG_END);
}

static void show_list(void)
{
    GT_SetGadgetAttrs(pg.g[G_LIST], pg.win, NULL, GTLV_Labels, ~0UL, TAG_END);
    make_lines();
    GT_SetGadgetAttrs(pg.g[G_LIST], pg.win, NULL, GTLV_Labels, (ULONG)&lvlist, GTLV_Selected, ~0UL, TAG_END);
    set_text(G_ADAPTER, adaptertext);
}

static void status(const char *s)
{
    strncpy(statustext, s, sizeof(statustext) - 1);
    set_text(G_STATUS, statustext);
}

static void clear_pass(void)
{
    wipe();
    GT_SetGadgetAttrs(pg.g[G_PASS], pg.win, NULL, GTST_String, (ULONG)"", TAG_END);
}

static int build(void)
{
    struct NewGadget ng;
    struct Gadget *g;
    int fw = pg.font->tf_XSize, fh = pg.font->tf_YSize, x, y, w, lw = amg_tlen(&pg, "Passphrase ") + 8, bh = amg_bh(&pg);
    w = pg.win->Width - pg.win->BorderLeft - pg.win->BorderRight;
    x = pg.win->BorderLeft + 8;
    y = pg.win->BorderTop + 4;
    (void)fw;
    g = CreateContext(&pg.glist);
    memset(&ng, 0, sizeof(ng));
    ng.ng_VisualInfo = pg.vi;
    ng.ng_TextAttr = pg.ta;

    ng.ng_LeftEdge = x + lw; ng.ng_TopEdge = y; ng.ng_Width = w - 16 - lw; ng.ng_Height = fh + 4;
    ng.ng_GadgetText = (UBYTE *)"Adapter"; ng.ng_Flags = PLACETEXT_LEFT; ng.ng_GadgetID = G_ADAPTER;
    g = pg.g[G_ADAPTER] = CreateGadget(TEXT_KIND, g, &ng, GTTX_Text, (ULONG)adaptertext, GTTX_Border, TRUE, TAG_END);
    y += fh + 8;

    ng.ng_TextAttr = &topaz8;                   /* the list in a fixed-width font, so the columns line up */
    ng.ng_LeftEdge = x; ng.ng_TopEdge = y; ng.ng_Width = w - 16; ng.ng_Height = 8 * 8 + 4;
    ng.ng_GadgetText = NULL; ng.ng_GadgetID = G_LIST;
    g = pg.g[G_LIST] = CreateGadget(LISTVIEW_KIND, g, &ng, GTLV_Labels, (ULONG)&lvlist, GTLV_ShowSelected, 0UL, TAG_END);
    ng.ng_TextAttr = pg.ta;
    y += 8 * 8 + 8;

    ng.ng_LeftEdge = x; ng.ng_TopEdge = y; ng.ng_Width = amg_tlen(&pg, "Forget") + 24; ng.ng_Height = bh;
    ng.ng_GadgetText = (UBYTE *)"Scan"; ng.ng_Flags = PLACETEXT_IN; ng.ng_GadgetID = G_SCAN;
    g = pg.g[G_SCAN] = CreateGadget(BUTTON_KIND, g, &ng, TAG_END);
    ng.ng_LeftEdge = x + w - 16 - ng.ng_Width;
    ng.ng_GadgetText = (UBYTE *)"Forget"; ng.ng_GadgetID = G_FORGET;
    g = pg.g[G_FORGET] = CreateGadget(BUTTON_KIND, g, &ng, TAG_END);
    y += bh + 6;

    ng.ng_LeftEdge = x + lw; ng.ng_TopEdge = y; ng.ng_Width = w - 16 - lw; ng.ng_Height = fh + 6;
    ng.ng_GadgetText = (UBYTE *)"Network"; ng.ng_Flags = PLACETEXT_LEFT; ng.ng_GadgetID = G_NAME;
    g = pg.g[G_NAME] = CreateGadget(STRING_KIND, g, &ng, GTST_MaxChars, 32UL, TAG_END);
    y += fh + 10;
    ng.ng_TopEdge = y; ng.ng_GadgetText = (UBYTE *)"Passphrase"; ng.ng_GadgetID = G_PASS;
    g = pg.g[G_PASS] = CreateGadget(STRING_KIND, g, &ng, GTST_MaxChars, 63UL, GTST_EditHook, (ULONG)&passhook, TAG_END);
    y += fh + 10;
    ng.ng_TopEdge = y; ng.ng_Height = fh + 4; ng.ng_GadgetText = NULL; ng.ng_GadgetID = G_STATUS;
    ng.ng_LeftEdge = x; ng.ng_Width = w - 16;
    g = pg.g[G_STATUS] = CreateGadget(TEXT_KIND, g, &ng, GTTX_Text, (ULONG)statustext, TAG_END);
    y += fh + 10;
    g = amg_buttons(&pg, g, y - pg.win->BorderTop, w, 0);
    return g != NULL;
}

static int inner_height(int fh)
{
    return 4 + (fh + 8) + (8 * 8 + 8) + (fh + 6 + 6) + (fh + 10) * 3 + fh + 6 + 6;
}

/* Save or Use: take what is typed. 1 = done, 0 = stay (the status says why) */
static int apply(int keep)
{
    const char *name = amg_string(pg.g[G_NAME]);
    char msg[100];
    int i, open = 0;
    uint8_t pmk[32];
    if (name[0]) {
        for (i = 0; i < nscan; i++)
            if (!strcmp(scan[i].ssid, name) && !(scan[i].sec & 0x07)) open = 1;
        if (slen) {
            if (slen < 8) { status("The passphrase is at least 8 characters."); return 0; }
            status("Working out the key (a 68020 takes a while)...");
            SetWindowPointer(pg.win, WA_BusyPointer, TRUE, TAG_END);
            i = zzp_wpa_pmk(secret, (const uint8_t *)name, (int)strlen(name), pmk);
            SetWindowPointer(pg.win, TAG_END);
            if (!i) {
                status("A passphrase is 8 to 63 plain characters."); return 0;
            }
        } else if (!open && find_net(name) < 0) {
            sprintf(msg, "Type the passphrase for %.40s.", name);
            status(msg);
            return 0;
        }
        if (slen || open) {
            i = find_net(name);
            if (i < 0) {
                if (nnets >= MAXNET) { status("16 networks are saved already: forget one first."); return 0; }
                i = nnets++;
            }
            memset(&nets[i], 0, sizeof(nets[i]));
            strncpy(nets[i].ssid, name, 32);
            nets[i].open = !slen;
            if (slen) memcpy(nets[i].pmk, pmk, 32);
            changed = 1;
        }
        memset(pmk, 0, sizeof(pmk));
        wipe();
    }
    if (!changed && !name[0]) return 1;
    if (!save(keep)) { status("Could not write ENV:" FILE_NAME); return 0; }
    return 1;
}

static void on_gadget(int id, UWORD code)
{
    char msg[100];
    int i;
    switch (id) {
    case G_LIST:
        if (code < nscan) {
            GT_SetGadgetAttrs(pg.g[G_NAME], pg.win, NULL, GTST_String, (ULONG)scan[code].ssid, TAG_END);
            clear_pass();
            if (!scan[code].ssid[0]) status("A hidden network: type its name.");
            else if (find_net(scan[code].ssid) >= 0) status("Saved. Type a new passphrase to change it, or Forget.");
            else if (!(scan[code].sec & 0x07)) status("An open network: no passphrase.");
            else if (scan[code].sec & 0x01) status("WEP: too old, ZZPlug will not join it.");
            else status("Type its passphrase, then Save.");
        }
        break;
    case G_SCAN:
        if (ask(0) < 0) { status(buf[0] ? buf : "ZZPlug is not running."); break; }
        scanning = 1;
        status("Scanning...");
        break;
    case G_FORGET: {
        const char *name = amg_string(pg.g[G_NAME]);
        i = find_net(name);
        if (i < 0) { status("That network is not saved."); break; }
        nets[i] = nets[--nnets];
        memset(&nets[nnets], 0, sizeof(nets[nnets]));
        changed = 1;
        sprintf(msg, "%.40s will be forgotten on Save or Use.", name);
        GT_SetGadgetAttrs(pg.g[G_NAME], pg.win, NULL, GTST_String, (ULONG)"", TAG_END);   /* (name is gone now) */
        clear_pass();
        status(msg);
        show_list();
        break;
    }
    }
}

int main(void)
{
    struct Screen *scr = NULL;
    APTR vi = NULL;
    struct MsgPort *tport = NULL;
    struct timerequest *treq = NULL;
    int timer_open = 0, done = 0, rc = RETURN_FAIL, result = AMG_CANCEL, w;
    const char * volatile keepver = ver;
    (void)keepver;

    IntuitionBase = (struct IntuitionBase *)OpenLibrary((STRPTR)"intuition.library", 37);
    GfxBase = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 37);
    GadToolsBase = OpenLibrary((STRPTR)"gadtools.library", 37);
    if (!IntuitionBase || !GfxBase || !GadToolsBase) goto out;
    if (!(buf = AllocMem(BUFLEN, MEMF_CLEAR)) || !(reply = CreateMsgPort())) goto out;
    if (!(tport = CreateMsgPort()) || !(treq = (struct timerequest *)CreateIORequest(tport, sizeof(*treq))) ||
        OpenDevice((STRPTR)TIMERNAME, UNIT_VBLANK, (struct IORequest *)treq, 0) != 0)
        goto out;
    timer_open = 1;
    load();
    read_scan();
    if (!(scr = LockPubScreen(NULL)) || !(vi = GetVisualInfo(scr, TAG_END))) goto out;
    w = 8 + 58 * 8 + 8 + 20;                    /* the list's 58 columns of Topaz, and room */
    if (w < amg_min_width(scr->Font)) w = amg_min_width(scr->Font);
    if (!amg_page_open(&pg, scr, vi, scr->Font, NULL, "ZZWiFi - WiFi networks", w, inner_height(scr->Font->ta_YSize))) goto out;
    ModifyIDCMP(pg.win, pg.win->IDCMPFlags | LISTVIEWIDCMP | IDCMP_GADGETDOWN | IDCMP_MOUSEMOVE);
    make_lines();
    strcpy(statustext, nnets ? "Pick a network, or type one; then its passphrase." : "No networks saved yet. Pick one, type its passphrase, Save.");
    if (!adaptertext[0]) strcpy(adaptertext, "?");
    if (!build()) goto out;
    amg_page_show(&pg);
    if (adaptertext[0] && strcmp(adaptertext, "ZZPlug is not running") && nscan == 0 && ask(0) >= 0) {
        scanning = 1;                           /* no scan yet: look now */
        status("Scanning...");
    }
    treq->tr_node.io_Command = TR_ADDREQUEST;
    treq->tr_time.tv_secs = 0; treq->tr_time.tv_micro = 500000;
    SendIO((struct IORequest *)treq);

    while (!done) {
        ULONG sig = Wait((1UL << pg.win->UserPort->mp_SigBit) | (1UL << tport->mp_SigBit) | SIGBREAKF_CTRL_C);
        struct IntuiMessage *m;
        if (sig & SIGBREAKF_CTRL_C) break;
        if (GetMsg(tport)) {
            if (scanning && ask(1) != 1) {
                scanning = 0;
                read_scan();
                show_list();
                sprintf(statustext, "%d network%s found.", nscan, nscan == 1 ? "" : "s");
                set_text(G_STATUS, statustext);
            }
            treq->tr_node.io_Command = TR_ADDREQUEST;
            treq->tr_time.tv_secs = 0; treq->tr_time.tv_micro = 500000;
            SendIO((struct IORequest *)treq);
        }
        while (!done && (m = GT_GetIMsg(pg.win->UserPort)) != NULL) {
            ULONG cl = m->Class;
            UWORD code = m->Code;
            struct Gadget *gad = (struct Gadget *)m->IAddress;
            GT_ReplyIMsg(m);
            switch (cl) {
            case IDCMP_CLOSEWINDOW: done = 1; result = AMG_CANCEL; break;
            case IDCMP_VANILLAKEY: if (code == 27) { done = 1; result = AMG_CANCEL; } break;
            case IDCMP_REFRESHWINDOW: GT_BeginRefresh(pg.win); GT_EndRefresh(pg.win, TRUE); break;
            case IDCMP_GADGETUP:
                if (gad->GadgetID == AMG_ID_CANCEL) { done = 1; result = AMG_CANCEL; }
                else if (gad->GadgetID == AMG_ID_SAVE || gad->GadgetID == AMG_ID_USE) {
                    if (apply(gad->GadgetID == AMG_ID_SAVE)) {
                        done = 1; result = gad->GadgetID == AMG_ID_SAVE ? AMG_SAVE : AMG_USE;
                        ask(3);                 /* ZZPlug: read the networks again and join */
                    }
                    else clear_pass();
                } else on_gadget(gad->GadgetID, code);
                break;
            }
        }
    }
    rc = RETURN_OK;
    (void)result;
out:
    wipe();
    memset(nets, 0, sizeof(nets));
    if (timer_open) { if (!CheckIO((struct IORequest *)treq)) AbortIO((struct IORequest *)treq); WaitIO((struct IORequest *)treq); CloseDevice((struct IORequest *)treq); }
    if (treq) DeleteIORequest((struct IORequest *)treq);
    if (tport) DeleteMsgPort(tport);
    amg_page_close(&pg);
    if (vi) FreeVisualInfo(vi);
    if (scr) UnlockPubScreen(NULL, scr);
    if (reply) DeleteMsgPort(reply);
    if (buf) { memset(buf, 0, BUFLEN); FreeMem(buf, BUFLEN); }
    if (GadToolsBase) CloseLibrary(GadToolsBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    return rc;
}
