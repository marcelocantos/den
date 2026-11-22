# Registered by run_tlc.py: stop_service identity (T94).
for design in ("current", "fixed"):
    for legacy in ("FALSE", "TRUE"):
        tag = "legacy" if legacy == "TRUE" else "new"
        consts = {"Design": f'"{design}"', "Legacy": legacy, "MaxPolls": "2", "MaxReuse": "2"}
        expect = "holds" if design == "fixed" else "violated"
        simple("Supervisor", f"sup-{tag}-nowrongsignal-{design}", consts, ["NoWrongSignal"], expect)
        simple("Supervisor", f"sup-{tag}-stoptruth-{design}", consts, ["StopTruth"],
               "holds")
