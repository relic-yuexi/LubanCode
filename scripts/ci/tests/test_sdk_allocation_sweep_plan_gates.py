"""Sharded/sampled allocation sweep receipts: plan pinning, coverage and merge; no native work."""
import json
import unittest

from scripts.ci.check_sdk_focused import (
    ALLOCATION_TEST, DEFAULT_ALLOCATION_PLAN, allocation_plan_points, allocation_registration_environment,
    allocation_test_names, check_allocation_owner_native, check_allocation_registration_environment,
    merge_allocation_shards, read_allocation_plan)

BASELINES = {"0": 101, "1": 102, "2": 103}
COMMAND = ["/real build/lubancore_sdk_tests", "--source-file=*test_lubancore_allocation_owner.cpp"]


def native_order(plan, baselines=BASELINES):
    """Independent re-statement of the C++ loop order (not the gate's helper)."""
    rows = []
    for path in range(3):
        count = baselines[str(path)]
        sampled = 0
        for ordinal in range(1, count + 1):
            if not (plan["stride"] <= 1 or (ordinal - 1) % plan["stride"] == 0 or ordinal == count):
                continue
            owner = (sampled + path) % plan["shards"]
            sampled += 1
            if owner == plan["shard"] or ordinal == count:  # own final ordinal always runs
                archived = (plan["material_stride"] <= 1 or (ordinal - 1) % plan["material_stride"] == 0
                            or ordinal == count)
                rows.append((path, ordinal, archived))
    return rows


def body(plan, declare=True, drop=None, extra=None, baselines=BASELINES):
    rows = native_order(plan, baselines)
    if drop is not None:
        rows = [row for row in rows if row[:2] != drop]
    if extra is not None:
        rows.append(extra)
    lines = ['Command: ' + ' '.join('"' + value + '"' for value in COMMAND),
             '[doctest] test cases: 1 | 1 passed | 0 failed',
             '[doctest] assertions: 100 | 100 passed | 0 failed', 'Test Passed.']
    lines += ['[sdk-allocation-owner-route] %d %d %d %d' % (kind, sized, size, route)
              for kind in range(8) for sized in (0, 1) for size in (0, 1, 257) for route in range(3)]
    lines += ['[sdk-allocation-owner] qualified_paths=144 image=/actual build/liblubancore.so']
    lines += ['[sdk-module-refusal] form=%d baseline=1 refused=1 host=0' % kind for kind in range(8)]
    lines += ['[sdk-module-refusal] qualified_forms=8 imports_restored=1']
    lines += ['[sdk-json-retirement] ordered=%d depth=%d allocations=0 sentinel_refused=1' % (ordered, depth)
              for ordered in (0, 1) for depth in (0, 32, 16384)]
    if declare and plan != DEFAULT_ALLOCATION_PLAN:
        lines.append('[sdk-returned-allocation-plan] shard=%d/%d stride=%d material_stride=%d' % (
            plan["shard"], plan["shards"], plan["stride"], plan["material_stride"]))
    root = '/actual build/allocation-matrix/shard-%d' % plan["shard"]
    for path in range(3):
        lines.append('[sdk-returned-allocation-baseline] path=%d allocations=%d refusals=0 retired=1 recovery_calls=0'
                     % (path, baselines[str(path)]))
        lines.append('[sdk-returned-allocation-materials] path=%d ordinal=0 directory=%s'
                     % (path, json.dumps('%s/%d-0/s' % (root, path))))
        mine = [row for row in rows if row[0] == path]
        for _, ordinal, archived in mine:
            lines.append('[sdk-returned-allocation-point] path=%d ordinal=%d allocations=%d phase=2 refusals=1 retired=1 '
                         'recovery_calls=0 state=%d persisted=1 finals=1 observations=1 terminals=%d'
                         % (path, ordinal, baselines[str(path)], 2 if path == 0 else 4, int(path != 2)))
            if archived:
                lines.append('[sdk-returned-allocation-materials] path=%d ordinal=%d directory=%s'
                             % (path, ordinal, json.dumps('%s/%d-%d/s' % (root, path, ordinal))))
        lines.append('[sdk-returned-allocation-sweep] path=%d baseline=%d points=%d'
                     % (path, baselines[str(path)], len(mine)))
    return '\n'.join(lines)


class AllocationSweepPlanGateTests(unittest.TestCase):
    def plan(self, shard=0, shards=4, stride=1, material_stride=1):
        return {"shard": shard, "shards": shards, "stride": stride, "material_stride": material_stride}

    def test_cache_defaults_reproduce_the_original_registration(self):
        plan = read_allocation_plan({})
        self.assertEqual(plan, {"shards": 1, "stride": 1, "material_stride": 1})
        self.assertEqual(allocation_test_names(plan), [ALLOCATION_TEST])
        self.assertEqual(allocation_registration_environment(plan, 0), [])

    def test_cache_rejects_non_positive_values(self):
        for raw in ("0", "-1", "x", "", "1.5"):
            with self.subTest(raw=raw), self.assertRaises(RuntimeError):
                read_allocation_plan({"LUBANCORE_ALLOCATION_SWEEP_SHARDS": raw})

    def test_shard_names_and_environment_are_pinned(self):
        plan = {"shards": 3, "stride": 1, "material_stride": 25}
        self.assertEqual(allocation_test_names(plan), [ALLOCATION_TEST + ".shard%d" % i for i in range(3)])
        good = {"ENVIRONMENT": ["LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0", *allocation_registration_environment(plan, 1)]}
        check_allocation_registration_environment(good, plan, 1)
        for wrong in (allocation_registration_environment(plan, 2), [], allocation_registration_environment(plan, 1)[:2]):
            with self.subTest(wrong=wrong), self.assertRaises(RuntimeError):
                check_allocation_registration_environment({"ENVIRONMENT": wrong}, plan, 1)

    def test_default_plan_forbids_a_plan_declaration(self):
        with self.assertRaises(RuntimeError):
            check_allocation_owner_native(body(DEFAULT_ALLOCATION_PLAN) + "\n[sdk-returned-allocation-plan] shard=0/1 stride=1 material_stride=1", COMMAND)

    def test_each_shard_passes_and_merge_covers_the_full_sweep(self):
        for stride, material_stride in ((1, 1), (1, 25), (50, 1), (7, 3)):
            shards = [check_allocation_owner_native(body(self.plan(i, 4, stride, material_stride)), COMMAND,
                                                    self.plan(i, 4, stride, material_stride)) for i in range(4)]
            merged = merge_allocation_shards(shards, {"shards": 4, "stride": stride, "material_stride": material_stride})
            full, _ = allocation_plan_points(BASELINES, self.plan(0, 1, stride, material_stride))
            self.assertEqual(merged["planned_points"], len(full))
            self.assertEqual(merged["ordinary_session_allocation_matrix"], "swept" if stride == 1 else "sampled")
            if stride == 1:
                self.assertEqual(len(full), sum(BASELINES.values()))

    def test_sampled_unsharded_plan_keeps_first_and_last_ordinals(self):
        plan = self.plan(0, 1, 50, 50)
        value = check_allocation_owner_native(body(plan), COMMAND, plan)
        ordinals = {(p["path"], p["ordinal"]) for p in value["returned_session_points"]}
        for path, count in BASELINES.items():
            self.assertIn((int(path), 1), ordinals)
            self.assertIn((int(path), count), ordinals)

    def test_shard_cannot_omit_add_or_misdeclare(self):
        plan = self.plan(1, 4)
        owned = native_order(plan)[0][:2]
        foreign = native_order(self.plan(2, 4))[0]
        for text in (body(plan, drop=owned), body(plan, extra=foreign), body(plan, declare=False),
                     body(plan).replace("shard=1/4", "shard=2/4")):
            with self.assertRaises(RuntimeError):
                check_allocation_owner_native(text, COMMAND, plan)

    def test_merge_rejects_missing_reordered_or_divergent_shards(self):
        shards = [check_allocation_owner_native(body(self.plan(i, 3)), COMMAND, self.plan(i, 3)) for i in range(3)]
        plan = {"shards": 3, "stride": 1, "material_stride": 1}
        with self.assertRaises(RuntimeError):
            merge_allocation_shards(shards[:2] + [None], plan)
        with self.assertRaises(RuntimeError):
            merge_allocation_shards([shards[1], shards[0], shards[2]], plan)
        divergent = [dict(shards[0], returned_session_baselines={"0": 91, "1": 102, "2": 103}), *shards[1:]]
        with self.assertRaises(RuntimeError):
            merge_allocation_shards(divergent, plan)
        duplicated = [shards[0], dict(shards[1], returned_session_points=shards[0]["returned_session_points"]), shards[2]]
        with self.assertRaises(RuntimeError):
            merge_allocation_shards(duplicated, plan)


    def test_merge_tolerates_small_cross_process_baseline_drift(self):
        # Windows measured 4006 in one shard process and 4007 in another.
        drifted = {"0": 101, "1": 103, "2": 102}
        for stride in (1, 50):
            plans = [self.plan(i, 4, stride, 25) for i in range(4)]
            shards = [check_allocation_owner_native(body(plans[i], baselines=drifted if i == 1 else BASELINES),
                                                    COMMAND, plans[i]) for i in range(4)]
            merged = merge_allocation_shards(shards, {"shards": 4, "stride": stride, "material_stride": 25})
            self.assertEqual(merged["returned_session_baselines"], {"0": 101, "1": 102, "2": 102})
            self.assertEqual(merged["returned_session_baseline_ceiling"], {"0": 101, "1": 103, "2": 103})
        far = {"0": 101, "1": 102, "2": 120}
        plans = [self.plan(i, 4) for i in range(4)]
        shards = [check_allocation_owner_native(body(plans[i], baselines=far if i == 2 else BASELINES),
                                                COMMAND, plans[i]) for i in range(4)]
        with self.assertRaises(RuntimeError):
            merge_allocation_shards(shards, {"shards": 4, "stride": 1, "material_stride": 1})

if __name__ == "__main__":
    unittest.main()
