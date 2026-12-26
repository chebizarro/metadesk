#!/usr/bin/env python3
"""Scripted org.freedesktop.impl.portal.FileChooser backend (md-72z1.37).

Stands in for the user's choice in a dialog: SaveFile answers with
SAVE_DIR/<current_name>, OpenFile with OPEN_FILE. The real
xdg-desktop-portal frontend and document portal do everything else (the
request object, the Response signal and exporting the file to the sandbox).
Runs only on a private dbus-run-session bus.
    portal_backend.py SAVE_DIR OPEN_FILE LOG
"""
import json
import sys

import gi
gi.require_version('Gio', '2.0')
from gi.repository import Gio, GLib

NAME = 'org.freedesktop.impl.portal.desktop.mdqual'
XML = '''<node><interface name="org.freedesktop.impl.portal.FileChooser">
<method name="OpenFile"><arg type="o" name="handle" direction="in"/><arg type="s" name="app_id" direction="in"/>
<arg type="s" name="parent_window" direction="in"/><arg type="s" name="title" direction="in"/>
<arg type="a{sv}" name="options" direction="in"/><arg type="u" name="response" direction="out"/>
<arg type="a{sv}" name="results" direction="out"/></method>
<method name="SaveFile"><arg type="o" name="handle" direction="in"/><arg type="s" name="app_id" direction="in"/>
<arg type="s" name="parent_window" direction="in"/><arg type="s" name="title" direction="in"/>
<arg type="a{sv}" name="options" direction="in"/><arg type="u" name="response" direction="out"/>
<arg type="a{sv}" name="results" direction="out"/></method>
</interface></node>'''


def main():
    save_dir, open_file, log_path = sys.argv[1:4]
    log = open(log_path, 'a')
    loop = GLib.MainLoop()

    def call(connection, sender, path, interface, method, params, invocation):
        handle, app_id, parent, title, options = params.unpack()
        if method == 'SaveFile':
            uri = GLib.filename_to_uri(f"{save_dir}/{options.get('current_name', 'unnamed')}", None)
        else:
            uri = GLib.filename_to_uri(open_file, None)
        log.write(json.dumps({'method': method, 'app_id': app_id, 'title': title,
                              'options': sorted(options), 'current_name': options.get('current_name'),
                              'answer': uri}) + '\n')
        log.flush()
        invocation.return_value(GLib.Variant('(ua{sv})', (0, {'uris': GLib.Variant('as', [uri])})))

    def acquired(connection, name):
        info = Gio.DBusNodeInfo.new_for_xml(XML).interfaces[0]
        connection.register_object('/org/freedesktop/portal/desktop', info, call, None, None)

    Gio.bus_own_name(Gio.BusType.SESSION, NAME, Gio.BusNameOwnerFlags.NONE, acquired,
                     lambda *a: print('backend ready', flush=True), lambda *a: loop.quit())
    loop.run()


if __name__ == '__main__':
    main()
