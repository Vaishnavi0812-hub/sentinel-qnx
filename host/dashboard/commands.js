/*
 * Allow-list of commands the browser may send to the target. Anything else
 * is rejected by the dashboard server; the gateway and the supervisor on the
 * target validate again (defence in depth).
 * SPDX-License-Identifier: MIT
 */
'use strict';

const ALLOWED = [
  /^start (\d{1,3}(\.\d{1,2})?)$/,
  /^rate (\d{1,3}(\.\d{1,2})?)$/,
  /^stop$/, /^ack$/,
  /^fault sensor (crash|hang|stuck|noise|clear)$/,
  /^fault pump crash$/,
  /^fault controller (crash|freeze)$/,
  /^hog (on( \d{1,3})?|off)$/,
  /^pi (on|off)$/,
  /^mode (isolated|monolithic)$/,
];

const isAllowed = (cmd) => typeof cmd === 'string' && cmd.length < 64 && ALLOWED.some((re) => re.test(cmd));

module.exports = { ALLOWED, isAllowed };
