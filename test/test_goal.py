from worlds.ys_chronicles.test.bases import YsChroniclesTestBase
from BaseClasses import CollectionState


TOWER_UPPER_ITEMS = [
    "Silver Sword", "Silver Shield", "Silver Armor",
    "Book of Ys (Hadal)", "Book of Ys (Tovah)", "Book of Ys (Dabbie)",
    "Darm Key", "Hammer", "Rod",
]


class TestGoalWithoutBossChecks(YsChroniclesTestBase):
    options = {"boss_checks": False}

    def test_dark_fact_location_not_created(self) -> None:
        self.assertNotIn(
            "Boss: Dark Fact",
            [loc.name for loc in self.multiworld.get_locations(self.player)],
        )

    def test_goal_requires_blue_amulet(self) -> None:
        self.multiworld.state = CollectionState(self.multiworld)
        self.collect_by_name(TOWER_UPPER_ITEMS)
        self.assertFalse(self.multiworld.has_beaten_game(self.multiworld.state, self.player))

        self.collect_by_name("Blue Amulet")
        self.assertTrue(self.multiworld.has_beaten_game(self.multiworld.state, self.player))


class TestAllBooksGoalWithoutBossChecks(YsChroniclesTestBase):
    options = {"boss_checks": False, "goal": "all_books"}


class TestAllBossesGoalWithoutBossChecks(YsChroniclesTestBase):
    options = {"boss_checks": False, "goal": "all_bosses"}
