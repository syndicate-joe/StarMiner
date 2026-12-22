#!/usr/bin/env python3
# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Checks of the StarMiner 601a firmware on a device in the local network.

  device_test.py ADDRESS                    the level "read": nothing is changed
  device_test.py ADDRESS settings control   one or more levels
  device_test.py ADDRESS --group sleep      single groups
  device_test.py --list                     levels and groups, no device needed

See README.md in the folder above for what each level changes on the device.
"""
import argparse
import json
import os
import sys
import time

import groups_control
import groups_power
import groups_read
import groups_settings
import groups_update
from device_client import SETTINGS, Kit, Service, Skip, Web, local_address, same

LEVELS = (
    ('read', groups_read.GROUPS, 'nothing on the device changes'),
    ('settings', groups_settings.GROUPS, 'settings are stored and taken back; nothing restarts'),
    ('control', groups_control.GROUPS, 'the device restarts, sleeps and changes its pool for a while; mining pauses'),
    ('power', groups_power.GROUPS, 'fan speed, target temperature and core voltage change inside the ranges of the web interface'),
    ('update', groups_update.GROUPS, 'the firmware and the web files of your build are installed'),
)
ALL = {name: call for _, groups, _ in LEVELS for name, call in groups.items()}
# groups that make no sense in the emulator: they are about pools, power, temperature and the fan
BOARD_ONLY = set(groups_power.GROUPS) | {'schedule', 'edges', 'zone', 'fallback', 'codes'}
SAVED = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'device-test-settings.json')


def summary(call):
    return (call.__doc__ or '').strip().split('\n')[0]


def show_list():
    for level, groups, change in LEVELS:
        print('%s: %s' % (level, change))
        for name, call in groups.items():
            print('    %-17s %s' % (name, summary(call)))


def save_state(kit, info, path):
    """Keeps settings, time zone and schedule of the device for --restore. The status holds no passwords, so the file has none."""
    if os.path.exists(path):
        raise SystemExit('%s exists: an earlier run did not end. Run "device_test.py ADDRESS --restore" first, or move the file away.' % path)
    schedule = kit.service.schedule()
    if schedule is None or kit.service.get('/api/v1/time_get').status != 200:
        raise SystemExit('The time zone and the schedule of the device could not be read.')
    saved = {'settings': {name: info[name] for name in SETTINGS if name in info and name != 'ssid'},
             'time_zone': kit.service.zone(), 'schedule': schedule}
    handle = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(handle, 'w', encoding='utf-8') as out:
        json.dump(saved, out, indent=1)
    return saved


def put_back(kit, saved):
    """Puts back every setting that differs, the time zone and the schedule, and starts mining again.

    Returns (names of what was put back, True when everything reads as before).
    """
    web, service, settings = kit.web, kit.service, saved['settings']

    def different(info):
        return [name for name in settings if not same(info.get(name), settings[name])]
    info, _ = kit.follow(lambda i: True, 90)
    if info is None or not service.wait_ready():
        return [], False
    names = different(info)
    done = list(names)
    if names:
        web.patch({name: settings[name] for name in names})
    if service.schedule() != saved['schedule']:
        service.post('/api/v1/scheduled', {'scheduleds': saved['schedule']})
        done.append('schedule')
    if service.zone() != saved['time_zone']:
        service.post('/api/v1/time_set', {'TimeArea': saved['time_zone']})
        done.append('time zone')
    # pools and the minimum fan speed are read at the start of the firmware, and power_on restarts the device too
    mark = kit.seconds_since_start()
    if any(name.startswith(('stratum', 'fallbackStratum')) or name == 'minFanSpeed' for name in names):
        web.call('POST', '/api/system/restart')
        done.append('restart')
        kit.wait_restart(mark)
    elif kit.asleep(web.info()) and not saved['schedule']:
        service.post('/api/v1/power_on')
        done.append('power_on')
        kit.wait_restart(mark)
    now = web.info()
    good = now is not None and not different(now) and service.wait_ready()
    return done, good and service.schedule() == saved['schedule'] and service.zone() == saved['time_zone']


def run_group(kit, name, saved):
    kit.group = name
    print('\n%s: %s' % (name, summary(ALL[name])), flush=True)
    if kit.emulator and name in BOARD_ONLY:
        kit.check('group skipped', 'not in the emulator', None)
        return
    try:
        ALL[name](kit)
    except Skip as reason:
        kit.check('group skipped', reason, None)
    finally:
        if saved is not None:
            done, good = put_back(kit, saved)
            if done or not good:
                kit.note('put back: %s%s' % (', '.join(done) or '-', '' if good else ' (NOT COMPLETE, see --restore)'))


def arguments():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('address', nargs='?', help='IPv4 address of the device, as its display shows it')
    parser.add_argument('levels', nargs='*', metavar='level', help='read (default), settings, control, power, update')
    parser.add_argument('--group', action='append', choices=sorted(ALL), metavar='NAME', help='run this group; can be given more than once')
    parser.add_argument('--firmware', metavar='FILE', help='application image of your build (esp-miner.bin), for the level "update"')
    parser.add_argument('--www', metavar='FILE', help='web files of your build (www.bin), for the level "update"')
    parser.add_argument('--output', metavar='FILE', help='write the table of results to this file as well')
    parser.add_argument('--yes', action='store_true', help='do not ask before the levels that change something')
    parser.add_argument('--emulator', action='store_true', help='the firmware runs in the emulator: skip what needs the board, and do not ask')
    parser.add_argument('--restore', action='store_true', help='put back what an interrupted run saved')
    parser.add_argument('--list', action='store_true', help='show levels and groups')
    parser.add_argument('--web-port', type=int, default=80, help='port of the web server (default 80)')
    parser.add_argument('--service-port', type=int, default=10800, help='port of the local service (default 10800)')
    options = parser.parse_args()
    if not options.list:
        if not options.address:
            parser.error('the address of the device is needed')
        try:
            options.address = local_address(options.address)
        except ValueError as error:
            parser.error('address: %s' % error)
        if options.restore and not os.path.exists(SAVED):
            parser.error('--restore: there is no %s, so every earlier run ended by itself' % SAVED)
        unknown = set(options.levels) - {level for level, _, _ in LEVELS}
        if unknown:
            parser.error('unknown level: %s' % ', '.join(sorted(unknown)))
    return parser, options


def main():
    parser, options = arguments()
    if options.list:
        show_list()
        return 0
    levels = options.levels or ([] if options.group else ['read'])
    wanted = [name for level, groups, _ in LEVELS for name in groups if level in levels or name in (options.group or [])]
    files = {}
    try:
        if options.firmware:
            files['firmware'] = groups_update.application(options.firmware)
        if options.www:
            files['www'] = groups_update.web_files(options.www)
    except (OSError, ValueError) as error:
        parser.error(str(error))

    kit = Kit(Web(options.address, options.web_port), Service(options.address, options.service_port), files, options.emulator)
    info = kit.web.info()
    if info is None or not kit.service.wait_ready(20):
        raise SystemExit('The device does not answer on ports %d and %d.' % (options.web_port, options.service_port))
    print('board %s, firmware %s, running from %s' % (info.get('boardVersion'), info.get('version'), info.get('runningPartition')))

    if options.restore:
        with open(SAVED, encoding='utf-8') as handle:
            done, good = put_back(kit, json.load(handle))
        print('put back: %s%s' % (', '.join(done) or 'nothing differs', '' if good else ' (NOT COMPLETE, run it again)'))
        if good:
            os.remove(SAVED)
        return 0 if good else 1

    changes = [(level, change) for level, groups, change in LEVELS if level != 'read' and set(groups) & set(wanted)]
    saved = None
    if changes:
        if not str(info.get('boardVersion')).startswith('601a'):
            raise SystemExit('The levels that change something are made for the board 601a.')
        for level, change in changes:
            print('%s: %s' % (level, change))
        if not (options.yes or options.emulator) and input('Type "yes" to start: ').strip() != 'yes':
            return 1
        saved = save_state(kit, info, SAVED)

    began = time.monotonic()
    complete = saved is None
    try:
        for name in wanted:
            run_group(kit, name, saved if name not in groups_read.GROUPS else None)
        complete = saved is None or put_back(kit, saved)[1]
    finally:
        counts = [sum(1 for r in kit.results if r[4] is state) for state in (True, False, None)]
        result = 'RESULT  %d passed, %d failed, %d skipped, %d minutes' % (counts[0], counts[1], counts[2], round((time.monotonic() - began) / 60))
        print('\n' + result)
        for row in kit.results:
            if row[4] is False:
                print(kit.line(row))
        if options.output:
            with open(options.output, 'w', encoding='utf-8') as out:
                out.write('\n'.join(kit.line(row) for row in kit.results) + '\n' + result + '\n')
        if saved is not None and complete:
            os.remove(SAVED)
        elif saved is not None:
            print('The settings of the device are kept in %s: run again with --restore.' % SAVED)
    return 1 if counts[1] or not counts[0] else 0


if __name__ == '__main__':
    sys.exit(main())
