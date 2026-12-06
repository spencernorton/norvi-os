"""Strict, byte-preserving edits for freedesktop desktop documents.

This parser deliberately understands only the structure needed for safe key
edits.  It does not normalize or round-trip unrelated content: comments,
ordering, translations, a UTF-8 BOM, mixed line endings, and the existing
presence or absence of a final newline remain untouched.
"""

from __future__ import annotations

import codecs
from dataclasses import dataclass

MAX_DESKTOP_DOCUMENT_BYTES = 1024 * 1024


class DesktopDocumentError(ValueError):
    """A desktop document cannot be identified or edited unambiguously."""


@dataclass
class _Line:
    content: str
    ending: str

    @classmethod
    def parse(cls, raw: str) -> _Line:
        if raw.endswith("\r\n"):
            return cls(raw[:-2], "\r\n")
        if raw.endswith(("\n", "\r")):
            return cls(raw[:-1], raw[-1])
        return cls(raw, "")


@dataclass(frozen=True)
class DesktopGroup:
    name: str
    start: int
    end: int


@dataclass(frozen=True)
class _Key:
    line: int
    value: str
    value_start: int


class DesktopDocument:
    """One UTF-8 desktop document whose unrelated bytes are retained.

    ``error_type`` lets a narrowly scoped caller preserve its public exception
    contract while sharing this neutral parser.  General callers receive
    :class:`DesktopDocumentError`.
    """

    def __init__(
        self,
        data: bytes,
        *,
        error_type: type[ValueError] = DesktopDocumentError,
    ):
        self._error_type = error_type
        if len(data) > MAX_DESKTOP_DOCUMENT_BYTES:
            raise error_type(
                "desktop file exceeds the "
                f"{MAX_DESKTOP_DOCUMENT_BYTES}-byte safety limit"
            )
        self._bom = data.startswith(codecs.BOM_UTF8)
        encoded = data[len(codecs.BOM_UTF8) :] if self._bom else data
        try:
            text = encoded.decode("utf-8", errors="strict")
        except UnicodeError as exc:
            raise error_type("desktop file is not valid UTF-8") from exc
        self.lines = [_Line.parse(line) for line in text.splitlines(keepends=True)]
        if text and not self.lines:
            self.lines = [_Line(text, "")]

    def _error(self, message: str) -> ValueError:
        return self._error_type(message)

    def to_bytes(self) -> bytes:
        text = "".join(line.content + line.ending for line in self.lines)
        encoded = text.encode("utf-8")
        return (codecs.BOM_UTF8 + encoded) if self._bom else encoded

    def groups(self) -> list[DesktopGroup]:
        starts: list[tuple[str, int]] = []
        for index, line in enumerate(self.lines):
            stripped = line.content.strip()
            if stripped.startswith("[") and stripped.endswith("]"):
                starts.append((stripped[1:-1], index))
        return [
            DesktopGroup(
                name,
                start,
                starts[offset + 1][1] if offset + 1 < len(starts) else len(self.lines),
            )
            for offset, (name, start) in enumerate(starts)
        ]

    def unique_group(self, name: str, *, required: bool) -> DesktopGroup | None:
        matches = [group for group in self.groups() if group.name == name]
        if len(matches) > 1:
            raise self._error(f"desktop file has duplicate [{name}] groups")
        if not matches:
            if required:
                raise self._error(f"desktop file has no [{name}] group")
            return None
        return matches[0]

    def action_groups(self) -> list[DesktopGroup]:
        actions = [
            group
            for group in self.groups()
            if group.name.startswith("Desktop Action ") and group.name != "Desktop Action "
        ]
        names: set[str] = set()
        for group in actions:
            if group.name in names:
                raise self._error(f"desktop file has duplicate [{group.name}] groups")
            names.add(group.name)
        return actions

    def _keys(self, group: DesktopGroup, key: str) -> list[_Key]:
        matches: list[_Key] = []
        for index in range(group.start + 1, group.end):
            content = self.lines[index].content
            stripped = content.lstrip()
            if not stripped or stripped.startswith(("#", ";")) or "=" not in content:
                continue
            equals = content.index("=")
            if content[:equals].strip() == key:
                matches.append(_Key(index, content[equals + 1 :], equals + 1))
        return matches

    def unique_value(
        self,
        group: DesktopGroup,
        key: str,
        *,
        required: bool = False,
    ) -> str | None:
        matches = self._keys(group, key)
        if len(matches) > 1:
            raise self._error(f"desktop file has duplicate {key}= keys in [{group.name}]")
        if not matches:
            if required:
                raise self._error(f"desktop file has no {key}= key in [{group.name}]")
            return None
        return matches[0].value

    def set_value(self, group_name: str, key: str, value: str | None) -> None:
        group = self.unique_group(group_name, required=value is not None)
        if group is None:
            return
        matches = self._keys(group, key)
        if len(matches) > 1:
            raise self._error(f"desktop file has duplicate {key}= keys in [{group.name}]")
        if matches:
            match = matches[0]
            if value is None:
                del self.lines[match.line]
            else:
                line = self.lines[match.line]
                line.content = line.content[: match.value_start] + value
            return
        if value is None:
            return

        # Insert immediately after the group header. Existing lines stay
        # untouched. A header-only document without a final newline gains the
        # required separator before the key, while the new key also remains
        # without a final newline.
        header = self.lines[group.start]
        key_ending = header.ending
        if not header.ending:
            header.ending = self._preferred_newline()
        self.lines.insert(group.start + 1, _Line(f"{key}={value}", key_ending))

    def _preferred_newline(self) -> str:
        for line in self.lines:
            if line.ending:
                return line.ending
        return "\n"


def desktop_entry_value(data: bytes, key: str) -> str | None:
    """Return one unambiguous value from the required Desktop Entry group."""

    document = DesktopDocument(data)
    group = document.unique_group("Desktop Entry", required=True)
    assert group is not None
    return document.unique_value(group, key)


def set_desktop_entry_value(data: bytes, key: str, value: str | None) -> bytes:
    """Set or remove one key in the unique Desktop Entry group."""

    document = DesktopDocument(data)
    document.unique_group("Desktop Entry", required=True)
    document.set_value("Desktop Entry", key, value)
    return document.to_bytes()


__all__ = [
    "MAX_DESKTOP_DOCUMENT_BYTES",
    "DesktopDocument",
    "DesktopDocumentError",
    "DesktopGroup",
    "desktop_entry_value",
    "set_desktop_entry_value",
]
