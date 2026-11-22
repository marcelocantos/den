# Registered by run_tlc.py: cask swap crash consistency.
for design in ("current", "fixed"):
    consts = {"Design": f'"{design}"', "MaxCrashes": "2", "MaxRestarts": "2"}
    expect = "holds" if design == "fixed" else "violated"
    simple("CaskSwap", f"cask-apppresent-{design}", consts, ["AppPresent"], expect)
    simple("CaskSwap", f"cask-recovers-{design}", consts, ["Recovers"], expect)
