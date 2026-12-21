/*
 * iwlwifi.h — Intel Wireless-AC 9560 (CNVi) native driver: public face
 *
 * The driver brings the card up in logged stages:
 *   0 absent      no supported PCI function found
 *   1 probed      BAR0 mapped, HW revision read
 *   2 prepared    host owns the device, clocks on (APM init)
 *   3 fw-parsed   embedded iwlwifi-9000-pu-b0-jf-b0-46.ucode validated
 *   4 rx-ready    FH receive queue armed
 *   5 fw-loaded   runtime sections transferred, load status complete
 *   6 alive       firmware answered with its ALIVE notification
 * Stages past ALIVE (mvm init commands, scan, association, WPA2) are not
 * implemented; IwlWifiScan / IwlWifiConnect report the stage reached
 * instead of pretending otherwise.
 */

#pragma once

#include "../include/types.h"

/* Probe + staged bring-up.  Called once from kernel Phase 7; returns
 * quickly when no card is present and never blocks boot unboundedly. */
void IwlWifiInit(void);

/* Highest stage reached (0..6 as above), and its short name. */
int         IwlWifiStage(void);
const char *IwlWifiStageName(void);

/* One-line status for the Terminal `wifi` command.  Below stage 6 it
 * carries the recorded stop reason and a register snapshot — on real
 * hardware this line (photographed) is the bring-up's telemetry. */
void IwlWifiStatus(char *buf, UINT32 cap);

/* User-facing scan/connect.  Both return false and explain themselves
 * in the log until the post-ALIVE 802.11 layer exists. */
bool IwlWifiScan(void);
bool IwlWifiConnect(const char *ssid, const char *key);
