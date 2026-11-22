# Registered by run_tlc.py: power-loss durability (T104).
for design in ("current", "fixed"):
    for rbd in ("TRUE", "FALSE"):
        tag = "reorder" if rbd == "TRUE" else "ordered"
        consts = {"Design": f'"{design}"', "RenameBeforeData": rbd}
        for inv in ("Readable", "DurableWhenReported", "KegWhole", "KegDurableWhenReported"):
            if design == "fixed":
                expect = "holds"
            elif inv in ("Readable", "KegWhole"):
                expect = "violated" if rbd == "TRUE" else "holds"
            else:
                expect = "violated"
            simple("Durability", f"dur-{tag}-{inv}-{design}", consts, [inv], expect)
