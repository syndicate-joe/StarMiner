# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Groups of the level "settings": a value is stored, read back and taken back. Nothing restarts the device."""
import json
import time

from device_client import MASK, Skip, digest, num, password_hidden, password_state, same
from groups_read import PUBLIC

STORED = (('displayTimeout', 10), ('rotation', 180), ('invertscreen', 1), ('temptarget', 62), ('minFanSpeed', 30),
          ('manualFanSpeed', 90), ('stratumSuggestedDifficulty', 2000), ('fallbackStratumSuggestedDifficulty', 2000),
          ('stratumExtranonceSubscribe', 1), ('fallbackStratumExtranonceSubscribe', 1), ('fallbackStratumPort', 3334),
          ('overclockEnabled', 1), ('hostname', 'miner-test'))
REFUSED = (('temptarget', 20), ('temptarget', 70), ('rotation', 45), ('manualFanSpeed', 150), ('minFanSpeed', 30.5),
           ('stratumPort', 70000), ('displayTimeout', 'abc'), ('hostname', 'h' * 40), ('stratumCoinType', 'XX'),
           ('display', 'NOPE'), ('invertscreen', 5), ('vtEvalSec', 5))
TUNING = ('voltageTuningEnabled', 'vtSearchDirection', 'vtMinVoltageMv', 'vtMaxVoltageMv', 'vtWarmupSec', 'vtTargetTemp', 'vtEvalSec')


def settings(kit):
    """settings through the web interface: valid values are stored, invalid values are refused"""
    web = kit.web
    start = web.info() or {}
    for name, value in STORED:
        old = start.get(name)
        if old is None or same(old, value):
            kit.check('store %s and take it back' % name, 'the field is absent or already has the test value', None)
            continue
        first = web.patch({name: value})
        stored = same((web.info() or {}).get(name), value)
        second = web.patch({name: old})
        back = same((web.info() or {}).get(name), old)
        kit.check('store %s and take it back' % name, '%s, %s; %s, %s' % (
            first.brief(), 'stored' if stored else 'NOT STORED', second.brief(), 'as before' if back else 'NOT TAKEN BACK'),
            first.status == 200 and stored and second.status == 200 and back)
    reply = web.patch({'displayTimeout': 11, 'rotation': 90})
    now = web.info() or {}
    web.patch({name: start.get(name) for name in ('displayTimeout', 'rotation')})
    kit.check('two settings in one request', reply.brief(),
              reply.status == 200 and same(now.get('displayTimeout'), 11) and same(now.get('rotation'), 90))
    reply = web.patch({'statsFrequency': 5})
    time.sleep(16)
    data = web.call('GET', '/api/system/statistics').json()
    web.patch({'statsFrequency': start.get('statsFrequency') or 0})
    labels, rows = data.get('labels') or [], data.get('statistics') or []
    kit.check('statistics are recorded at an interval of 5 s', '%s, %d rows after 16 s' % (reply.brief(), len(rows)),
              reply.status == 200 and bool(rows) and all(len(row) == len(labels) for row in rows))
    for name, value in REFUSED:
        before = (web.info() or {}).get(name)
        reply = web.patch({name: value})
        unchanged = same((web.info() or {}).get(name), before)
        kit.check('refuse %s = %s' % (name, repr(value)[:12]), '%s, %s' % (reply.brief(), 'unchanged' if unchanged else 'CHANGED'),
                  reply.status == 400 and unchanged)
    reply = web.patch({'temptarget': 62 if not same(start.get('temptarget'), 62) else 61, 'rotation': 45})
    unchanged = same((web.info() or {}).get('temptarget'), start.get('temptarget'))
    kit.check('one valid and one invalid value in one request: nothing is stored', '%s, %s' % (
        reply.brief(), 'unchanged' if unchanged else 'CHANGED'), reply.status == 400 and unchanged)
    reply = web.call('PATCH', '/api/system', raw=b'{"displayTimeout": ', headers={'Content-Type': 'application/json'})
    kit.check('refuse a request that is not complete JSON', reply.brief(), reply.status == 400)
    kit.check_settings(start)


def service_settings(kit):
    """settings through the local service, and the password placeholder sent back"""
    dev, web = kit.service, kit.web
    start = web.info() or {}
    mark = kit.seconds_since_start()
    network = dev.get('/api/v1/wifi_get').json.get('network') or {}
    pools = dev.pools()
    if network.get('station_psk') != MASK or not all(password_hidden(p.get('passwd')) for p in pools):
        raise Skip('this group needs firmware that returns the placeholder instead of a stored password')

    slots = dev.schedule()
    good = {'on_hour': 0, 'on_min': 0, 'on_sec': 0, 'off_hour': 23, 'off_min': 59, 'off_sec': 59}
    reply = dev.post('/api/v1/scheduled', {'scheduleds': [good, dict(good, on_hour=99)]})
    kit.check('refuse a schedule with one invalid entry', reply.brief(), reply.refused())
    unchanged = slots is not None and dev.schedule() == slots
    if not unchanged and slots is not None:
        dev.post('/api/v1/scheduled', {'scheduleds': slots})
    kit.check('the stored schedule', 'unchanged' if unchanged else 'CHANGED', unchanged)

    reply = dev.post('/api/v1/wifi_set', {'station_ssid': network.get('station_ssid') or '', 'station_psk': MASK})
    kit.check('wifi_set with the same name and the placeholder', reply.brief(), reply.status == 200)
    kept = [{k: p[k] for k in ('url', 'port', 'user', 'passwd', 'tls') if k in p} for p in pools]
    if len(kept) >= 2:
        reply = dev.post('/api/v1/pools', {'pools': kept})
        kit.check('the pools sent back as they were read', reply.brief(), reply.code == 0)
    reply = dev.post('/api/v1/config_set', {n: MASK for n in ('wifiPass', 'stratumPassword', 'fallbackStratumPassword')})
    kit.check('config_set with the placeholder for three passwords', reply.brief(), reply.code == 0)
    station = (dev.get('/api/v1/wifi_get').json.get('network') or {}).get('station_psk')
    kit.check('the Wi-Fi password is still hidden (the group "restart" shows that it is still the right one)',
              password_state(station), password_hidden(station))

    counter, uptime = kit.seconds_since_start() or 0, num(web.info(), 'uptimeSeconds')
    # the counter has 32 bits in milliseconds
    kit.check('time_get counts the seconds since the start', '%d s, up-time of the status %d s' % (counter, uptime), abs(counter - uptime % 4294967) < 15)
    zone = dev.zone()
    other = 'UTC+1' if zone != 'UTC+1' else 'UTC+2'
    first = dev.post('/api/v1/time_set', {'TimeArea': other})
    stored = dev.zone() == other
    second = dev.post('/api/v1/time_set', {'TimeArea': zone})
    kit.check('time_set stores the time zone; taken back', '%s, %s; %s' % (first.brief(), 'stored' if stored else 'NOT STORED', second.brief()),
              first.code == 0 and stored and dev.zone() == zone)

    names = ('displayTimeout', 'temptarget', 'rotation')
    values = dev.config(*names)
    kit.check('config_get of three settings', ', '.join('%s=%s' % (n, values.get(n)) for n in names), all(n in values for n in names))
    first = dev.post('/api/v1/config_set', {'displayTimeout': 7})
    stored = same(dev.config('displayTimeout').get('displayTimeout'), 7)
    second = dev.post('/api/v1/config_set', {'displayTimeout': values.get('displayTimeout', -1)})
    back = same(dev.config('displayTimeout').get('displayTimeout'), values.get('displayTimeout'))
    kit.check('config_set stores a setting; taken back', '%s, %s; %s' % (first.brief(), 'stored' if stored else 'NOT STORED', second.brief()),
              first.code == 0 and stored and back)
    for title, param in (('a value below the limit', {'temptarget': 20}), ('a value that is not allowed', {'rotation': 45}),
                         ('one valid and one invalid value', {'displayTimeout': 8, 'temptarget': 20})):
        reply = dev.post('/api/v1/config_set', param)
        unchanged = dev.config(*names) == values
        kit.check('config_set refuses ' + title, '%s, %s' % (reply.brief(), 'unchanged' if unchanged else 'CHANGED'), reply.refused() and unchanged)

    if len(kept) >= 2 and 'port' in kept[1]:
        port = 3334 if kept[1]['port'] != 3334 else 3335
        first = dev.post('/api/v1/pools', {'pools': [kept[0], dict(kept[1], port=port)]})
        now = dev.pools()
        second = dev.post('/api/v1/pools', {'pools': kept})
        kit.check('pools stores another fallback port; taken back', '%s; %s' % (first.brief(), second.brief()),
                  first.code == 0 and len(now) >= 2 and now[1].get('port') == port and digest(dev.pools()) == digest(pools))
        for title, param in (('a port above 65535', [dict(kept[0], port=70000), kept[1]]), ('a list with one entry', [kept[0]])):
            reply = dev.post('/api/v1/pools', {'pools': param})
            unchanged = digest(dev.pools()) == digest(pools)
            if not unchanged:
                dev.post('/api/v1/pools', {'pools': kept})
            kit.check('pools refuses ' + title, '%s, %s' % (reply.brief(), 'unchanged' if unchanged else 'CHANGED'), reply.refused() and unchanged)

    reply = dev.post('/api/v1/power_mode', {'power_mode': 'turbo'})
    kit.check('power_mode refuses an unknown word', reply.brief(), reply.refused())
    for title, param in (('without an address and a checksum', {}),
                         ('for another board and model', {'url': 'http://192.0.2.1/x.bin', 'md5sum': '0' * 32, 'hw_version': 'none', 'model': 'none'})):
        reply = dev.post('/api/v1/upgrade', {'upgrade': param})
        kit.check('upgrade %s is refused' % title, reply.brief(), reply.refused())
    time.sleep(3)
    text, running = kit.no_restart_since(mark)
    kit.check('the device keeps running', text, running and kit.awake(web.info()))
    kit.check_settings(start)


def access_write(kit):
    """the Origin rule of the web server, with requests that would change something"""
    web = kit.web
    before = web.info() or {}
    mark = kit.seconds_since_start()
    for method, path, body in (('PATCH', '/api/system', {'displayTimeout': 9}), ('POST', '/api/system/identify', None),
                               ('POST', '/api/v1/led_start', None), ('POST', '/api/system/voltage-tuning', {'action': 'clear'}),
                               ('POST', '/api/system/restart', None)):
        reply = web.call(method, path, body=body, headers=PUBLIC)
        kit.check('public Origin: %s %s is refused' % (method, path), reply.brief(), reply.status == 401)
    for path in ('/api/system/OTA', '/api/system/OTAWWW'):
        reply = web.call('POST', path, raw=b'\x00' * 16, headers=PUBLIC)
        kit.check('public Origin: POST %s is refused' % path, reply.brief(), reply.status == 401)
    time.sleep(6)
    now = web.info() or {}
    text, running = kit.no_restart_since(mark)
    kit.check('nothing happened: no restart, same setting, web interface still there', text,
              running and same(before.get('displayTimeout'), now.get('displayTimeout')) and web.call('GET', '/').status == 200)


def identify(kit):
    """the identify commands of both services (the display shows a greeting, the LED flashes)"""
    first, second = (kit.web.call('POST', '/api/system/identify') for _ in range(2))
    kit.check('web: identify switches on, then off', '%s / %s' % (first.brief(), second.brief()),
              first.status == 200 and second.status == 200 and first.text() != second.text())
    for name in ('led_start', 'led_stop'):
        reply = kit.web.call('POST', '/api/v1/' + name)
        kit.check('web: ' + name, '%s, code %s' % (reply.brief(), reply.json().get('code')), reply.status == 200 and reply.json().get('code') == 0)
    for name, wanted in (('led_start', 'flash'), ('led_stop', 'normal')):
        reply = kit.service.post('/api/v1/' + name)
        state = reply.json.get('led_status')
        kit.check('local service: ' + name, '%s, led_status %s' % (reply.brief(), state), reply.code == 0 and state == wanted)


def tuning_rules(kit):
    """the limits of the voltage tuning, the frequency and the core voltage"""
    web = kit.web
    start = web.info() or {}
    mark = kit.seconds_since_start()
    stored_before = web.tuned_frequencies()

    def unchanged():
        now = web.info() or {}
        return all(same(now.get(n), start.get(n)) for n in TUNING + ('frequency', 'coreVoltage'))
    for values in ({'vtTargetTemp': 59}, {'vtTargetTemp': 67}, {'vtWarmupSec': 601}, {'vtSearchDirection': 'sideways'},
                   {'vtMinVoltageMv': 1150, 'vtMaxVoltageMv': 1100}, {'vtMaxVoltageMv': 999}, {'vtEvalSec': 119}, {'vtEvalSec': 601},
                   {'voltageTuningEnabled': 'yes'}, {'frequency': 0}, {'frequency': 100000}, {'coreVoltage': 0}, {'frequency': 'fast'}):
        reply = web.patch(values)
        kept = unchanged()
        kit.check('refuse ' + json.dumps(values), '%s, %s' % (reply.brief(), 'unchanged' if kept else 'CHANGED'), reply.status == 400 and kept)
    for name, value in (('vtWarmupSec', 61 if start.get('vtWarmupSec') != 61 else 62), ('vtEvalSec', 180 if start.get('vtEvalSec') != 180 else 240),
                        ('vtSearchDirection', 'up' if start.get('vtSearchDirection') == 'down' else 'down')):
        first = web.patch({name: value})
        stored = (web.info() or {}).get(name) == value
        second = web.patch({name: start.get(name)})
        kit.check('store %s = %s and take it back' % (name, value), '%s, %s; %s' % (first.brief(), 'stored' if stored else 'NOT STORED', second.brief()),
                  first.status == 200 and stored and second.status == 200 and unchanged())
    for title, body, wanted in (('an unknown action', {'action': 'unknown'}, 400),
                                ('a frequency that is not stored', {'action': 'delete', 'frequency_mhz': 999}, 404)):
        reply = web.call('POST', '/api/system/voltage-tuning', body=body)
        kit.check('stored tuning results: refuse ' + title, reply.brief(), reply.status == wanted)
    kit.check('the stored tuning results', '%d entries' % len(stored_before), web.tuned_frequencies() == stored_before)
    text, running = kit.no_restart_since(mark)
    now = web.info() or {}
    kit.check('no restart and no new search', '%s, stage %s' % (text, now.get('vtStage')), running and kit.awake(now) and num(now, 'vtStage') != 1)


GROUPS = {'settings': settings, 'service-settings': service_settings, 'access-write': access_write,
          'identify': identify, 'tuning-rules': tuning_rules}
