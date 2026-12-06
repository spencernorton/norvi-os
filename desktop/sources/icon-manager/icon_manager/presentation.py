"""Display-independent helpers for operation feedback."""
from __future__ import annotations

from collections.abc import MutableSequence


def begin_post_commit_feedback(warnings: MutableSequence[str]) -> None:
    """Discard warnings left by an earlier operation before starting another."""

    warnings.clear()


def consume_post_commit_feedback(
    success_message: str,
    warnings: MutableSequence[str],
) -> tuple[str, ...]:
    """Return one success message followed by every warning, exactly once."""

    current = tuple(warnings)
    warnings.clear()
    return (success_message, *(f"Warning: {warning}" for warning in current))
