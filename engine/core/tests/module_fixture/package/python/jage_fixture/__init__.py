"""The fixture module's Python package."""

from jage.modules import fixture as _fixture


def answer() -> int:
    return int(_fixture.fixture_answer()) + int(_fixture.FixtureShip().speed)
