"""Real user-session D-Bus service for the native Settings Icons panel.

Run with ``python3 -m icon_manager.service``. This does not install or activate
anything, and never changes icons unless an explicit semantic operation is sent.
"""

from __future__ import annotations

import os
import signal
import threading
from functools import partial
from pathlib import Path
from typing import Any

from .service_core import (
    ASSET,
    HEALTH,
    LIMITS,
    MANAGER,
    OPERATION,
    OPERATIONS,
    RESOURCE,
    ROOT,
    TERMINAL,
    ManagerCore,
    ServiceError,
)
from .service_workflows import BATCH, PLAN
from .service_workflows import METHODS as WORKFLOW_METHODS
from .service_workflows import submit as submit_workflow


class SessionService:
    def __init__(self) -> None:
        import gi

        gi.require_version("Gio", "2.0")
        from gi.repository import Gio, GLib

        self.Gio, self.GLib = Gio, GLib
        self.connection = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.loop = GLib.MainLoop()
        self.connection.connect("closed", lambda *_args: self.loop.quit())
        self.registrations: dict[tuple[str, str], int] = {}
        self.uid_cache: dict[str, int] = {}
        self.interfaces: dict[str, Any] = {}
        self._pending_notifications: dict[tuple[str, str], dict[str, Any]] = {}
        self._notification_lock = threading.Lock()
        self._notification_source = 0
        self._pending_reads: dict[str, int] = {}
        self._closed_read_owners: set[str] = set()
        for path in sorted((Path(__file__).parent / "interfaces").glob("*.xml")):
            info = Gio.DBusNodeInfo.new_for_xml(path.read_text())
            for interface in info.interfaces:
                self.interfaces[interface.name] = interface
        schema_source = Gio.SettingsSchemaSource.get_default()
        schema = schema_source.lookup("org.gnome.shell", True) if schema_source else None
        self.shell_settings = (
            Gio.Settings.new_full(schema, None, None)
            if schema and schema.has_key("favorite-apps")
            else None
        )
        self.core = ManagerCore(
            notify=self.notify,
            favorite_provider=partial(self.shell_settings.get_strv, "favorite-apps")
            if self.shell_settings is not None
            else None,
        )
        self._register(ROOT, MANAGER)
        self._register(ROOT, OPERATIONS)
        self.subscription = self.connection.signal_subscribe(
            "org.freedesktop.DBus",
            "org.freedesktop.DBus",
            "NameOwnerChanged",
            "/org/freedesktop/DBus",
            None,
            Gio.DBusSignalFlags.NONE,
            self.owner_changed,
        )
        self.timer = GLib.timeout_add_seconds(15, self.poll)

    def authorize(self, sender: str) -> None:
        if sender not in self.uid_cache:
            reply = self.connection.call_sync(
                "org.freedesktop.DBus",
                "/org/freedesktop/DBus",
                "org.freedesktop.DBus",
                "GetConnectionUnixUser",
                self.GLib.Variant("(s)", (sender,)),
                self.GLib.VariantType.new("(u)"),
                self.Gio.DBusCallFlags.NONE,
                500,
                None,
            )
            self.uid_cache[sender] = reply.unpack()[0]
        if self.uid_cache[sender] != os.getuid():
            raise ServiceError("PermissionDenied", "Only this user may access Icon Manager")

    def _register(self, path: str, interface: str) -> None:
        key = path, interface
        if key not in self.registrations:
            self.registrations[key] = self.connection.register_object(
                path, self.interfaces[interface], self.invoke, self.get_property, None
            )

    def sync_exports(self) -> None:
        with self.core.lock:
            for path in self.core.operations:
                self._register(path, OPERATION)
            for path, resource in self.core.resources.items():
                self._register(path, resource.interface)
                self._register(path, RESOURCE)
            for path, interface in list(self.registrations):
                if path.startswith(ROOT + "/resources/") and path not in self.core.resources:
                    self.connection.unregister_object(self.registrations.pop((path, interface)))

    def notify(self, path: str, interface: str, properties: dict[str, Any]) -> None:
        with self._notification_lock:
            self._pending_notifications[(path, interface)] = properties
            if not self._notification_source:
                self._notification_source = self.GLib.timeout_add(100, self.flush_notifications)

    def flush_notifications(self) -> bool:
        with self._notification_lock:
            pending = self._pending_notifications
            self._pending_notifications = {}
            self._notification_source = 0
        for (path, interface), properties in pending.items():
            self._notify(path, interface, properties)
        return self.GLib.SOURCE_REMOVE

    def _notify(self, path: str, interface: str, properties: dict[str, Any]) -> bool:
        self.sync_exports()
        if path == ROOT:
            for name in (
                "SnapshotChanged",
                "ApplicationsChanged",
                "ArtworkChanged",
                "HealthChanged",
            ):
                self.connection.emit_signal(
                    None, ROOT, MANAGER, name, self.GLib.Variant("(t)", (self.core.revision,))
                )
        elif interface == OPERATION:
            info = self.interfaces[interface]
            changed = {
                name: self.GLib.Variant(prop.signature, properties[name])
                for prop in info.properties
                for name in [prop.name]
                if name in properties
            }
            self.connection.emit_signal(
                None,
                path,
                "org.freedesktop.DBus.Properties",
                "PropertiesChanged",
                self.GLib.Variant("(sa{sv}as)", (interface, changed, [])),
            )
            if properties.get("State") in TERMINAL:
                self.connection.emit_signal(
                    None,
                    path,
                    interface,
                    "Finished",
                    self.GLib.Variant("(ss)", (properties["State"], properties["ResultCode"])),
                )
        return self.GLib.SOURCE_REMOVE

    def get_property(self, _connection, sender, path, interface, name):
        self.authorize(sender)
        self.sync_exports()
        with self.core.lock:
            if interface == OPERATION:
                value = self.core.operations[path].properties[name]
            else:
                resource = self.core.get_resource(path, sender)
                value = resource.expires if interface == RESOURCE else resource.properties[name]
        spec = next(prop for prop in self.interfaces[interface].properties if prop.name == name)
        return self.GLib.Variant(spec.signature, value)

    def invoke(self, _connection, sender, path, interface, method, parameters, invocation):
        try:
            self.authorize(sender)
            args = parameters.unpack()
            if interface == MANAGER and method in ("GetApplication", "GetArtwork", "GetHistory"):
                self.read_async(sender, method, args, invocation)
                return
            if interface == MANAGER:
                signature, result = self.manager_call(sender, method, args, invocation)
            elif interface == OPERATIONS:
                if method == "CreateRequest":
                    signature, result = "(sx)", self.core.create_request(*args)
                elif method == "LookupRequest":
                    signature, result = "(bo)", self.core.lookup(args[0], owner=sender)
                elif method == "ListOperations":
                    with self.core.lock:
                        signature, result = (
                            "(aos)",
                            self.core._page(
                                sorted(self.core.operations), args[0], args[1], "operations"
                            ),
                        )
                else:
                    raise ServiceError("Unsupported", "Unknown operations method")
            elif interface == OPERATION and method == "Cancel":
                signature, result = "(b)", (self.core.cancel(path),)
            elif interface == RESOURCE and method == "Release":
                self.core.get_resource(path, sender)
                with self.core.lock:
                    self.core.dispose_resource(path)
                signature, result = "()", ()
            elif interface == ASSET and method == "OpenReadOnly":
                resource = self.core.get_resource(path, sender, ASSET)
                descriptor = os.open(resource.payload, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    descriptors = self.Gio.UnixFDList.new()
                    handle = descriptors.append(descriptor)
                    invocation.return_value_with_unix_fd_list(
                        self.GLib.Variant("(h)", (handle,)), descriptors
                    )
                finally:
                    os.close(descriptor)
                return
            elif interface == HEALTH and method == "GetRecentRepairs":
                resource = self.core.get_resource(path, sender, HEALTH)
                rows = [
                    (identity, "repair", "ok", resource.properties["LastMaintenanceAtMs"])
                    for identity in resource.payload["repairs_recent"]
                ]
                signature, result = "(a(sssx)s)", self.core._page(rows, args[0], args[1], path)
            elif interface in (PLAN, BATCH) and method == "GetPage":
                resource = self.core.get_resource(path, sender, interface)
                rows = resource.payload.rows if interface == PLAN else resource.payload
                signature = "(a(sssss)s)" if interface == PLAN else "(a(ssssas)s)"
                result = self.core._page(rows, args[0], args[1], path)
            else:
                raise ServiceError(
                    "Unsupported", "This workflow is not implemented in the service yet"
                )
            self.sync_exports()
            invocation.return_value(self.GLib.Variant(signature, result))
        except ServiceError as exc:
            invocation.return_dbus_error("tech.norvi.Settings.Error." + exc.code, str(exc))
        except (ValueError, TypeError, KeyError, OSError) as exc:
            invocation.return_dbus_error(
                "tech.norvi.Settings.Error.InvalidArgument", str(exc)[:4096]
            )

    def read_async(self, sender: str, method: str, args: tuple[Any, ...], invocation) -> None:
        if self._pending_reads.get(sender, 0) >= 2 or sum(self._pending_reads.values()) >= 8:
            raise ServiceError("Busy", "Too many preview reads are pending")
        self._pending_reads[sender] = self._pending_reads.get(sender, 0) + 1

        def work():
            result: tuple[str, tuple[Any, ...]] | None = None
            failure = None
            created: list[str] = []
            self.core.resource_tracking.paths = created
            try:
                if sender in self._closed_read_owners:
                    raise ServiceError(
                        "Cancelled", "Client disconnected before preview preparation"
                    )
                if method == "GetApplication":
                    result = "(o)", (self.core.prepare_application(args[0], sender),)
                elif method == "GetHistory":
                    result = "(a(ssxo))", (self.core.history_items(args[0], owner=sender),)
                else:
                    result = "(a(sssbo)su)", self.core.artwork_page(*args, owner=sender)
            except ServiceError as exc:
                failure = exc
            except Exception as exc:
                failure = ServiceError("PreviewUnavailable", str(exc))
            finally:
                del self.core.resource_tracking.paths

            def reply():
                remaining = self._pending_reads[sender] - 1
                closed = sender in self._closed_read_owners
                if remaining:
                    self._pending_reads[sender] = remaining
                else:
                    del self._pending_reads[sender]
                    self._closed_read_owners.discard(sender)
                if closed or failure:
                    with self.core.lock:
                        for path in created:
                            self.core.dispose_resource(path)
                    exc = failure or ServiceError("Cancelled", "Client disconnected")
                    invocation.return_dbus_error("tech.norvi.Settings.Error." + exc.code, str(exc))
                else:
                    assert result is not None
                    self.sync_exports()
                    invocation.return_value(self.GLib.Variant(result[0], result[1]))
                return self.GLib.SOURCE_REMOVE

            self.GLib.idle_add(reply)

        self.core.executor.submit(work)

    def manager_call(
        self, sender: str, method: str, args: tuple[Any, ...], invocation
    ) -> tuple[str, tuple[Any, ...]]:
        if method == "GetCapabilities":
            return "(uuasa{su})", (1, 0, self.core.capabilities, LIMITS)
        if method == "GetSnapshot":
            return "(stbssssb)", self.core.snapshot()
        if method == "GetApplications":
            return "(ta(ssssbbo)su)", self.core.applications(
                args[0], args[1], args[2], args[3], sender
            )
        if method == "GetApplication":
            raise ServiceError(
                "Unsupported", "Application previews require the asynchronous reader"
            )
        if method == "GetHealth":
            return "(o)", (self.core.health_resource(sender),)
        if method == "GetArtwork":
            raise ServiceError("Unsupported", "Artwork previews require the asynchronous reader")
        if method == "GetHistory":
            raise ServiceError("Unsupported", "History previews require the asynchronous reader")
        if method == "GetSets":
            return "(a(ssux)s)", self.core.sets_page(*args)
        if method == "Refresh":

            def refresh(operation):
                self.core.checkpoint(operation, "scan")
                self.core.refresh()
                self.core._require_ready()
                return "/", ""

            return "(o)", (self.core.submit(args[0], method, [], refresh),)
        if method == "PrepareArtwork":
            descriptors = invocation.get_message().get_unix_fd_list()
            if descriptors is None:
                raise ServiceError("InvalidArgument", "Artwork must be passed as a Unix FD")
            descriptor = descriptors.get(args[1])
            return "(o)", (self.core.prepare_fd(args[0], descriptor, args[2], sender),)
        if method == "PrepareStoredArtwork":
            return "(o)", (self.core.prepare_stored(args[0], args[1], args[2], args[3], sender),)
        if method == "ApplyArtwork":
            return "(o)", (self.core.apply(args[0], args[1], args[2], args[3], args[4], sender),)
        if method == "RecoverIcon":
            return "(o)", (self.core.recover(*args),)
        if method in WORKFLOW_METHODS:
            descriptor = None
            if method == "PrepareImport":
                descriptors = invocation.get_message().get_unix_fd_list()
                if descriptors is None:
                    raise ServiceError("InvalidArgument", "Import requires a Unix FD")
                descriptor = descriptors.get(args[1])
            return "(o)", (submit_workflow(self.core, sender, method, args, descriptor),)
        raise ServiceError(
            "Unsupported", "This workflow has not been implemented; check capabilities"
        )

    def owner_changed(self, _connection, _sender, _path, _interface, _signal, parameters):
        name, old, new = parameters.unpack()
        if name.startswith(":") and old and not new:
            if name in self._pending_reads:
                self._closed_read_owners.add(name)
            self.uid_cache.pop(name, None)
            self.core.release_owner(name)
            self.sync_exports()

    def poll(self) -> bool:
        self.core.collect_resources()
        self.sync_exports()
        self.core.check_external_changes()
        return self.GLib.SOURCE_CONTINUE

    def run(self) -> int:
        reply = self.connection.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "RequestName",
            self.GLib.Variant("(su)", (MANAGER, 4)),
            self.GLib.VariantType.new("(u)"),
            self.Gio.DBusCallFlags.NONE,
            1000,
            None,
        )
        if reply.unpack() != (1,):
            raise ServiceError("Busy", "Another service owns the Icon Manager session name")
        for signum in (signal.SIGINT, signal.SIGTERM):
            self.GLib.unix_signal_add(self.GLib.PRIORITY_DEFAULT, signum, self.quit)
        try:
            self.loop.run()
        finally:
            self.connection.signal_unsubscribe(self.subscription)
            self.GLib.source_remove(self.timer)
            self.core.close()
            with self._notification_lock:
                if self._notification_source:
                    self.GLib.source_remove(self._notification_source)
                    self._notification_source = 0
                self._pending_notifications.clear()
            for registration in self.registrations.values():
                self.connection.unregister_object(registration)
        return 0

    def quit(self) -> bool:
        self.loop.quit()
        return self.GLib.SOURCE_REMOVE


def main() -> int:
    try:
        return SessionService().run()
    except ServiceError as exc:
        print(f"Icon Manager service: {exc}", file=__import__("sys").stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
