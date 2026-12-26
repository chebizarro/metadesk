#!/usr/bin/env python3
"""Inside the installed Flatpak sandbox: the FileChooser requests the viewer
makes, answered through the real portal and document portal (md-72z1.37).

SaveFile mirrors src/client/file_picker_linux.c (handle_token, current_name,
a Response on the predicted request path, one local file:// URI) and then
writes through the returned path, as a download does. OpenFile is the
upload direction: the returned document path must be readable here while the
host path behind it is not.
    python3 - SUGGESTED_NAME PAYLOAD HOST_OPEN_PATH < portal_client.py
"""
import json
import os
import sys

import gi
gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib

PORTAL, DESKTOP = 'org.freedesktop.portal.Desktop', '/org/freedesktop/portal/desktop'


def request(bus, method, title, options, token):
    sender = bus.get_unique_name()[1:].replace('.', '_')
    expected = f'{DESKTOP}/request/{sender}/{token}'
    loop, reply = GLib.MainLoop(), {}

    def response(connection, sender, path, interface, signal, params):
        reply['code'], reply['results'] = params.unpack()
        loop.quit()

    sub = bus.signal_subscribe(PORTAL, 'org.freedesktop.portal.Request', 'Response', expected,
                               None, Gio.DBusSignalFlags.NONE, response)
    options = {'handle_token': GLib.Variant('s', token), **options}
    handle = bus.call_sync(PORTAL, DESKTOP, 'org.freedesktop.portal.FileChooser', method,
                           GLib.Variant('(ssa{sv})', ('', title, options)), GLib.VariantType('(o)'),
                           Gio.DBusCallFlags.NONE, 5000, None).unpack()[0]
    assert handle == expected, (handle, expected)
    GLib.timeout_add_seconds(20, loop.quit)  # failure bound, not a pacing delay
    loop.run()
    bus.signal_unsubscribe(sub)
    assert reply.get('code') == 0, reply
    uris = reply['results']['uris']
    assert len(uris) == 1, uris
    path, host = GLib.filename_from_uri(uris[0])
    assert path.startswith('/') and host in (None, '', 'localhost'), uris
    return path


def main():
    name, payload, host_open = sys.argv[1:4]
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    result = {'app': os.environ.get('FLATPAK_ID')}
    saved = request(bus, 'SaveFile', 'Save file from host', {'current_name': GLib.Variant('s', name)}, 'metadesk_0')
    with open(saved, 'x' if not os.path.exists(saved) else 'w') as stream:
        stream.write(payload)
    result['save_path'] = saved
    opened = request(bus, 'OpenFile', 'Upload file to host', {}, 'metadesk_1')
    with open(opened) as stream:
        result['open_read'] = stream.read()
    result['open_path'] = opened
    try:
        open(host_open).close()
        result['host_path_readable'] = True
    except OSError as error:
        result['host_path_readable'] = False
        result['host_path_error'] = error.strerror
    print('PORTAL ' + json.dumps(result))


if __name__ == '__main__':
    main()
