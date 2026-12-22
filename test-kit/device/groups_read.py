# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
"""Groups of the level "read": requests that store nothing on the device."""
import re

from device_client import num, password_hidden, password_state

PUBLIC = {'Origin': 'https://example.com'}
PRIVATE = {'Origin': 'http://192.168.1.50'}

# plausible readings of a 601a board (12 V input) that is mining
LIMITS = {'temp': (20, 90), 'vrTemp': (20, 100), 'power': (3, 45), 'voltage': (10500, 13500), 'current': (100, 40000),
          'coreVoltageActual': (900, 1300), 'frequency': (300, 800), 'fanrpm': (500, 12000), 'fanspeed': (5, 100),
          'wifiRSSI': (-95, -10), 'freeHeap': (1e6, 1e8), 'hashRate': (100, 2000), 'expectedHashrate': (500, 2000),
          'uptimeSeconds': (1, 1e9), 'nominalVoltage': (12, 12), 'maxPower': (10, 100)}


def web(kit):
    """the routes of the web server: status, statistics, web interface, recovery page"""
    get = lambda path, **more: kit.web.call('GET', path, **more)
    info = kit.web.info() or {}
    kit.check('GET /api/system/info', '%d fields' % len(info), bool(info))
    kit.check('firmware and web interface report the same version; ESP-IDF 5.5', '%s / %s / %s' % (
        info.get('version'), info.get('axeOSVersion'), info.get('idfVersion')),
        bool(info.get('version')) and info.get('version') == info.get('axeOSVersion')
        and str(info.get('idfVersion')).startswith('v5.5'))
    kit.check('board, chip, running partition', '%s / %s / %s' % (
        info.get('boardVersion'), info.get('ASICModel'), info.get('runningPartition')),
        str(info.get('boardVersion')).startswith('601a') and info.get('ASICModel') == 'BM1370'
        and info.get('runningPartition') in ('factory', 'ota_0', 'ota_1'))
    outside = ['%s=%s' % (k, info.get(k)) for k, (low, high) in LIMITS.items() if k not in info or not low <= num(info, k) <= high]
    kit.board_check('%d measured values are plausible' % len(LIMITS), ', '.join(outside) or 'all inside the limits', not outside)
    named = [k for k in info if re.search(r'pass|psk|secret', k, re.I)]
    kit.check('the status carries no password', ', '.join(named) or 'no such field', all(password_hidden(info[k]) for k in named))
    kit.board_check('Wi-Fi is connected, the access point is off', '%s / %s' % (info.get('wifiStatus'), info.get('apEnabled')),
                    info.get('wifiStatus') == 'Connected!' and not info.get('apEnabled'))

    reply = get('/api/system/asic')
    kit.check('GET /api/system/asic', '%s, %d fields' % (reply.brief(), len(reply.json())), reply.status == 200 and 'ASICModel' in reply.json())
    reply = get('/api/system/statistics')
    labels = reply.json().get('labels') or []
    kit.check('GET /api/system/statistics', '%s, %d columns' % (reply.brief(), len(labels)), reply.status == 200 and len(labels) >= 10)
    if len(labels) >= 3:
        reply = get('/api/system/statistics?columns=%s,%s' % (labels[0], labels[1]))
        chosen = reply.json().get('labels') or []
        kit.check('statistics with two selected columns', '%s, columns %s' % (reply.brief(), ', '.join(chosen)),
                  reply.status == 200 and chosen == [labels[0], labels[1], labels[-1]])
    reply = get('/api/system/voltage-tuning')
    points = reply.json().get('points') or []
    kit.check('GET /api/system/voltage-tuning', '%s, %d stored results, room for %s' % (reply.brief(), len(points), reply.json().get('capacity')),
              reply.status == 200 and 'capacity' in reply.json())

    reply = get('/api/system/network-diagnostics')
    data = reply.json()
    server, service = (data.get(k) if isinstance(data.get(k), dict) else {} for k in ('server', 'service'))
    active = [k for k in ('loginValid', 'requestInflight', 'lastHttpCode', 'lastLoginMs', 'lastUpdateMs', 'consecutiveFailures') if server.get(k)]
    active += [k for k in ('lastRxMs', 'pubTopicNum', 'subTopicNum', 'clientId') if service.get(k)]
    kit.check('network diagnostics: the cloud session shows no login, no request and no message',
              '%s, %s' % (reply.brief(), ', '.join(active) or 'nothing'), reply.status == 200 and bool(data) and not active)

    reply = get('/recovery')
    kit.check('GET /recovery: the built-in recovery page', '%s, %d bytes' % (reply.brief(), len(reply.data)),
              reply.status == 200 and 'AxeOS Recovery' in reply.text() and '/api/system/OTAWWW' in reply.text())
    reply = get('/')
    names = sorted(set(re.findall(r'(?:src|href)="([^"#?]+\.(?:js|css|ico|png|svg|woff2?))"', reply.text())))
    kit.check('GET /: the web interface', '%s, %d bytes, names %d files' % (reply.brief(), len(reply.data), len(names)),
              reply.status == 200 and '<html' in reply.text().lower() and bool(names))
    served = [get('/' + name.lstrip('/'), timeout=30) for name in names]
    good = sum(1 for r in served if r.status == 200 and r.raw)
    kit.check('every file that the page names is served', '%d of %d' % (good, len(names)), bool(names) and good == len(names))
    reply = get('/no/such/page')
    kit.check('an unknown page leads to the start page', '%s, Location %s' % (reply.brief(), reply.headers.get('location')),
              reply.status == 302 and reply.headers.get('location') == '/')
    reply = get('/api/system/no-such-route')
    kit.check('an unknown API route', '%s, %s' % (reply.brief(), reply.json().get('error')),
              reply.status == 404 and reply.json().get('error') == 'unknown route')
    reply = kit.web.call('OPTIONS', '/api/system')
    methods = reply.headers.get('access-control-allow-methods') or ''
    kit.check('OPTIONS /api/system', '%s, %s' % (reply.brief(), methods), reply.status == 200 and 'PATCH' in methods)


def access(kit):
    """the Origin rule of the web server, with read requests"""
    for method, path in (('GET', '/api/system/info'), ('GET', '/api/system/asic'), ('GET', '/api/system/statistics'),
                         ('GET', '/api/system/voltage-tuning'), ('GET', '/api/system/network-diagnostics'),
                         ('GET', '/recovery'), ('OPTIONS', '/api/system'), ('GET', '/api/system/no-such-route')):
        reply = kit.web.call(method, path, headers=PUBLIC)
        kit.check('public Origin: %s %s is refused' % (method, path), reply.brief(), reply.status == 401)
    reply = kit.web.call('GET', '/api/system/info', headers=PRIVATE)
    kit.check('private Origin: GET /api/system/info is answered', reply.brief(), reply.status == 200)


def service(kit):
    """the local service on port 10800: read commands, hidden passwords, the Origin, Host and method rules"""
    dev = kit.service
    reply = dev.get('/api/v1/support')
    listed = reply.json.get('Support') or []
    kit.check('GET support', '%s, %d commands listed' % (reply.brief(), len(listed)), reply.status == 200 and bool(listed))
    reply = dev.get('/api/v1/info')
    info = reply.json
    kit.check('GET info', '%s, %d fields' % (reply.brief(), len(info)), reply.status == 200 and 'app_version' in info)
    states = [password_state(p.get('passwd')) for p in info.get('pools') or [] if isinstance(p, dict)]
    kit.check('info: the pool passwords are hidden', ', '.join(states), bool(states) and set(states) <= {'placeholder', 'empty'})
    station = (info.get('network') or {}).get('station_psk')
    kit.check('info: the Wi-Fi password is hidden', password_state(station), password_hidden(station))
    reply = dev.get('/api/v1/wifi_get')
    station = (reply.json.get('network') or {}).get('station_psk')
    kit.check('GET wifi_get: the Wi-Fi password is hidden', '%s, %s' % (reply.brief(), password_state(station)),
              reply.status == 200 and password_hidden(station))
    reply = dev.get('/local/product/duid')
    kit.check('GET product/duid: the identifier that a command carries', '%s, %s' % (reply.brief(), 'present' if reply.json.get('duid') else 'absent'),
              reply.status == 200 and bool(reply.json.get('duid')))
    for name in ('heart', 'time_get'):
        reply = dev.get('/api/v1/' + name)
        kit.check('GET ' + name, reply.brief(), reply.status == 200)
    reply = dev.post('/api/v1/pools_get')
    states = [password_state(p.get('passwd')) for p in reply.json.get('pools') or [] if isinstance(p, dict)]
    kit.check('POST pools_get: the pool passwords are hidden', '%s, %s' % (reply.brief(), ', '.join(states)),
              reply.code == 0 and bool(states) and set(states) <= {'placeholder', 'empty'})
    names = ('wifiPass', 'stratumPassword', 'fallbackStratumPassword')
    param = dev.config(*names)
    kit.check('POST config_get: three password settings are hidden', ', '.join(password_state(param.get(n)) for n in names),
              all(password_hidden(param.get(n)) for n in names))
    dev.tick += 1
    sent = dev.tick
    reply = dev.http('POST', '/api/v1/pools_get', body={'duid': dev.duid, 'cmd': '/api/v1/pools_get', 'tick': sent})
    kit.check('the reply repeats the counter of the command', 'sent %s, got %s' % (sent, reply.json.get('tick')), reply.json.get('tick') == sent)
    good = sum(1 for _ in range(30) if dev.get('/api/v1/heart').status == 200)
    kit.check('30 requests one after another', '%d answered' % good, good == 30)

    for origin, wanted in ((None, 200), ('http://192.168.1.50', 200), ('http://10.1.2.3:8080', 200),
                           ('https://example.com', 401), ('http://example.com', 401), ('null', 401),
                           ('http://192.168.1.50.example.com', 401), ('http://8.8.8.8', 401)):
        reply = dev.http('GET', '/api/v1/time_get', headers=[('Origin', origin)] if origin else [])
        kit.check('%s: %s' % ('Origin ' + origin if origin else 'no Origin', 'answered' if wanted == 200 else 'refused'),
                  reply.brief(), reply.status == wanted)
    for title, host, wanted in (('example.com', 'example.com', 401), ('www.example.com:10800', 'www.example.com:10800', 401),
                                ('miner.local', 'miner.local', 200), ('miner', 'miner', 200),
                                ('(no Host line)', None, 200), ('(the address of the device)', dev.address, 200)):
        reply = dev.http('GET', '/api/v1/time_get', host=host)
        kit.check('Host %s: %s' % (title, 'answered' if wanted == 200 else 'refused'), reply.brief(), reply.status == wanted)
    reply = dev.post('/api/v1/pools_get', headers=[('Origin', 'https://example.com')])
    kit.check('POST pools_get with a public Origin is refused', reply.brief(), reply.status == 401)

    for name in ('pools_get', 'scheduled_get', 'config_get', 'led_start', 'led_stop'):
        reply = dev.get('/api/v1/' + name)
        kit.check('GET on the POST command %s is refused' % name, '%s, Allow: %s' % (reply.brief(), reply.headers.get('allow')),
                  reply.status == 405 and 'POST' in (reply.headers.get('allow') or ''))
    reply = dev.http('OPTIONS', '/api/v1/info')
    kit.check('OPTIONS', reply.brief(), reply.status == 204)


def limits(kit):
    """the time and size limits of the local service"""
    dev = kit.service

    def closed(title, start, low, high, every=None):
        # A busy computer or a busy network can spoil one measurement, so there are three tries.
        for _ in range(3):
            seconds = dev.seconds_until_closed(start, every)
            good = seconds is not None and low <= seconds <= high
            if good:
                break
        kit.check(title, 'still open after the limit' if seconds is None else 'closed after %.1f s' % seconds, good)
    closed('a connection that sends nothing', b'', 4.0, 7.0)
    closed('a request that stops in the middle', b'GET /api/v1/he', 1.5, 4.0)
    closed('a request that arrives one byte per second', b'GET /api/v1/he', 9.0, 13.0, every=1.0)
    reply = dev.exchange(b'GET /' + b'a' * 9000 + b' HTTP/1.1\r\n\r\n', wait=14.0)
    kit.check('a request larger than the receive buffer of 8192 bytes', reply.brief(), not reply.raw)
    reply = dev.exchange(b'POST /api/v1/time_get HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}', wait=6.0)
    kit.check('a request with two Content-Length lines', reply.brief(), not reply.raw)
    reply = dev.get('/api/v1/heart')
    kit.check('the service answers the next request', reply.brief(), reply.status == 200)


GROUPS = {'web': web, 'access': access, 'service': service, 'limits': limits}
