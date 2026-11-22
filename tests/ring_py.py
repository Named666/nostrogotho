"""Python twin of ring.c's virtual shard ranges (tests only)."""
def vrange(shard, bits):
    if bits == 0: return "00" * 32, "ff" * 32
    top = shard << (24 - bits); last = top | ((1 << (24 - bits)) - 1)
    return "%06x" % top + "00" * 29, "%06x" % last + "ff" * 29
