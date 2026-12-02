targets = [
    "solvang",
    "redacted_a",
    "vienna",
]

le_targets = [
    # keep sorted
    "vienna-le",
]

lw_variants = [
    # keep sorted
    "consolidate",
    "perf",
]

le_variants = [
    "debug-defconfig",
    "defconfig",
]

def get_all_lw_variants():
    return [(t, v) for t in targets for v in lw_variants]

def get_all_le_variants():
    return [(t, v) for t in le_targets for v in le_variants]

def get_all_variants():
    return get_all_lw_variants() + get_all_le_variants()
