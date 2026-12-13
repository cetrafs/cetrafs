package main

import (
	"fmt"
	"strings"
	"time"
)

// RunZeroScan: a TRIM zeroed in place under a peer is given back once
// the peer has left (kmod/zscan.c).
//
// Under nofilelock, b holding the image open is a live migration's
// destination. A punch on a cannot free while b may have the blocks
// mapped: it zeroes them in place and marks the image. What only two
// nodes can show:
//
//  1. with b in the file, a's punch succeeds, both nodes read the zeros
//     and the rest whole, nothing is freed, and the image is marked;
//  2. while b is still in, a's own punch -- which zeroes again -- starts
//     no pass;
//  3. b closes; a's next punch (no peer now) finds the mark and starts a
//     pass, which gives back exactly the blocks the earlier punches
//     zeroed (whole sparse units of zeros, everything else stamped);
//     both nodes then read the zeros where they were and the stamp
//     everywhere else -- b's cached view of the old blocks included;
//  4. a peer that opens, writes the range and closes INSIDE a give-back
//     step: the step is pinned, so its open waits and its write survives.
//     CONTROL zscan_no_pin: the open goes straight in and the write is
//     freed with the range.
//
// fsck clean after. Parts 1-3 have no negative control here
// (tests/kernel/zero_scan.sh has the mark's and the re-read's); part 4
// has its own.
func RunZeroScan(clients []*Client, baseDir string) (bool, error) {
	if len(clients) < 2 {
		return false, fmt.Errorf("zero-scan needs at least 2 clients")
	}
	a, b := clients[0], clients[1]
	setParam := func(c *Client, name, v string) error {
		return callOK(c, "mod_param", ModParamArgs{Name: name, Value: v})
	}
	defer func() {
		_ = setParam(a, "auto_defrag_max_iops", "0")
		_ = setParam(a, "auto_defrag_busy_pct", "5")
		if uerr := ensureUnmounted(clients); uerr != nil {
			fmt.Printf("WARNING: cleanup unmount failed: %v\n", uerr)
		}
	}()
	if err := ensureUnmounted(clients); err != nil {
		return false, err
	}
	if err := mountAllNoFileLock(clients); err != nil {
		return false, err
	}

	const (
		mib    = int64(1) << 20
		stamp  = "ZSCAN-A"
		bstamp = "ZSCAN-B"
		never  = "ZSCAN-NEVER-WRITTEN"
	)
	dir := baseDir + "/zero-scan"
	img := dir + "/img"
	size := 32 * mib
	fmt.Printf("=== zero-scan: a TRIM under a peer, given back after it leaves, %s <-> %s ===\n", a.Name, b.Name)
	ok := true

	if err := callOK(a, "mkdir", MkdirArgs{Path: dir}); err != nil {
		return false, fmt.Errorf("setup mkdir %s: %w", dir, err)
	}
	offs := make([]int64, size/dioBlock)
	for i := range offs {
		offs[i] = int64(i) * dioBlock
	}
	if err := callOK(a, "write_at", WriteAtArgs{Path: img, Offset: 0, Size: 0, Create: true}); err != nil {
		return false, fmt.Errorf("%s: create %s: %w", a.Name, img, err)
	}
	var wr DioWriteResult
	resp, e := a.Call("dio_write", DioWriteArgs{Path: img, Offsets: offs, Stamp: stamp, Par: 16, Fsync: true})
	if err := decodeResult(a.Name, resp, e, &wr); err != nil {
		return false, fmt.Errorf("%s: writing %s: %w", a.Name, img, err)
	}
	if wr.Failed > 0 {
		return false, fmt.Errorf("%s: writing %s: %d blocks failed, first: %s", a.Name, img, wr.Failed, wr.FirstError)
	}

	zeroed := map[int64]bool{}
	bset := map[int64]bool{} // blocks b wrote (part 4)
	mark := func(off, length int64) {
		for o := off; o < off+length; o += dioBlock {
			zeroed[o] = true
		}
	}
	verify := func(c *Client, label string) {
		var must, mustB []int64
		nz := 0
		for off := int64(0); off < size; off += dioBlock {
			switch {
			case bset[off]:
				mustB = append(mustB, off)
			case zeroed[off]:
				nz++
			default:
				must = append(must, off)
			}
		}
		for _, direct := range []bool{false, true} {
			var v VerifyBlocksResult
			resp, e := c.Call("verify_blocks", VerifyBlocksArgs{Path: img, Size: size, Direct: direct,
				Stamps: []string{stamp, bstamp}, Forbidden: never,
				Must: []DioMust{{Stamp: stamp, Offsets: must}, {Stamp: bstamp, Offsets: mustB}}})
			l := fmt.Sprintf("%s (direct=%v on %s)", label, direct, c.Name)
			if err := decodeResult(c.Name, resp, e, &v); err != nil {
				check(&ok, l, false, err.Error())
				continue
			}
			check(&ok, l, v.Missing == 0 && v.Garbage == 0 && v.Forbidden == 0 && v.Valid[stamp] == len(must) &&
				v.Valid[bstamp] == len(mustB) && v.Zero == nz,
				fmt.Sprintf("valid %v zero %d (want %d) missing %d garbage %d of %d blocks; %s",
					v.Valid, v.Zero, nz, v.Missing, v.Garbage, v.Blocks, strings.Join(v.Details, "; ")))
		}
	}
	counter := func(key string) int64 {
		v, err := infoCounter(a, key)
		if err != nil {
			check(&ok, "info counter "+key, false, err.Error())
			return -1
		}
		return v
	}
	punch := func(off, length int64) error {
		return callOK(a, "fallocate", FallocateArgs{Path: img, Offset: off, Length: length, Mode: 0x02 | fallocKeepSize})
	}

	verify(a, "setup: the image reads back whole")

	// --- 1. b in the file: a's punch zeroes in place and marks ---
	var h OpenHoldResult
	resp, e = b.Call("open_hold", OpenHoldArgs{Path: img, Mode: "rdonly"})
	if err := decodeResult(b.Name, resp, e, &h); err != nil {
		return false, fmt.Errorf("%s: open_hold %s: %w", b.Name, img, err)
	}
	var hr HeldIOResult
	resp, e = b.Call("read_held", HeldIOArgs{Handle: h.Handle, Offset: 4 * mib, Size: int(8 * mib)})
	if err := decodeResult(b.Name, resp, e, &hr); err != nil {
		return false, fmt.Errorf("%s: read_held: %w", b.Name, err)
	}
	pz0, mk0, fr0 := counter("peer_zeroed"), counter("zscan_marks"), counter("zscan_freed_blocks")
	err := punch(4*mib, 8*mib)
	pz1, mk1 := counter("peer_zeroed"), counter("zscan_marks")
	check(&ok, fmt.Sprintf("1: %s's punch succeeds with %s in the file, zeroed in place and the image marked", a.Name, b.Name),
		err == nil && pz1 == pz0+1 && mk1 == mk0+1,
		fmt.Sprintf("err %v, peer_zeroed +%d, zscan_marks +%d (want 1 and 1)", err, pz1-pz0, mk1-mk0))
	if err != nil || pz1 != pz0+1 {
		return ok, nil // setup: the peer path was not taken; nothing below means anything
	}
	mark(4*mib, 8*mib)
	verify(a, "1: the zeros and the rest whole")
	verify(b, "1: the peer in the file sees them too")

	// --- 2. b still in: a's punch zeroes again, and starts no pass ---
	ps0 := counter("zscan_passes")
	err = punch(20*mib, 1*mib)
	time.Sleep(3 * time.Second)
	ps1 := counter("zscan_passes")
	check(&ok, "2: a second punch under the peer starts no pass", err == nil && ps1 == ps0,
		fmt.Sprintf("err %v, zscan_passes +%d", err, ps1-ps0))
	if err == nil {
		mark(20*mib, 1*mib)
	}
	check(&ok, "2: nothing given back while the peer is in", counter("zscan_freed_blocks") == fr0, "")

	// --- 3. b leaves; a's next punch starts the pass ---
	if err := callOK(b, "close", CloseArgs{Handle: h.Handle}); err != nil {
		return false, fmt.Errorf("%s: close: %w", b.Name, err)
	}
	// The pass is a background one, under the defrag brakes: lift the
	// ceiling so a spinning test LUN does not set the scenario's length.
	for _, g := range [][2]string{{"auto_defrag_max_iops", "1000000"}, {"auto_defrag_busy_pct", "0"}} {
		if err := setParam(a, g[0], g[1]); err != nil {
			return false, fmt.Errorf("%s: set %s: %w", a.Name, g[0], err)
		}
	}
	d0 := counter("zscan_done")
	if err := punch(30*mib, 1*mib); err != nil {
		return false, fmt.Errorf("%s: the trigger punch: %w", a.Name, err)
	}
	mark(30*mib, 1*mib)
	deadline := time.Now().Add(120 * time.Second)
	for counter("zscan_done") == d0 && time.Now().Before(deadline) {
		time.Sleep(500 * time.Millisecond)
	}
	want := (8*mib + 1*mib) / dioBlock
	got := counter("zscan_freed_blocks") - fr0
	check(&ok, fmt.Sprintf("3: with %s gone the pass gave back exactly the %d zeroed blocks", b.Name, want),
		counter("zscan_done") > d0 && got == want,
		fmt.Sprintf("zscan_done +%d, freed %d (want %d), stopped %d", counter("zscan_done")-d0, got, want,
			counter("zscan_stopped")))
	verify(a, "3: after the give-back, zeros where they were and the rest whole")
	verify(b, "3: and the node that had the old blocks mapped reads the same")

	// --- 4. a peer opens, writes and closes INSIDE a give-back step ---
	// Under nofilelock no lock keeps b out, and a data-only write
	// stamps nothing the publish compares: between the step's zero
	// check and its free, b's write would be freed with the range. The
	// step is pinned, so b's open waits for it and then maps the file
	// as published. rebuild_stall_pre_ms holds each step (after its zero
	// check, before its publish) long enough for b to arrive.
	// CONTROL zscan_no_pin first: b's open goes straight in.
	step := func(label, noPin string, base int64) {
		resp, e := b.Call("open_hold", OpenHoldArgs{Path: img, Mode: "rdonly"})
		if err := decodeResult(b.Name, resp, e, &h); err != nil {
			check(&ok, label+": setup open on "+b.Name, false, err.Error())
			return
		}
		if err := punch(base, 4*mib); err != nil {
			check(&ok, label+": setup punch under the peer", false, err.Error())
			return
		}
		mark(base, 4*mib)
		_ = callOK(b, "close", CloseArgs{Handle: h.Handle})
		if err := setParam(a, "zscan_no_pin", noPin); err != nil {
			check(&ok, label+": set zscan_no_pin", false, err.Error())
			return
		}
		defer func() { _ = setParam(a, "zscan_no_pin", "0") }()
		// The pass waits 3 s between its look and its step
		// (zscan_stall_ms), so the trigger punch is over before the
		// step's own stall is armed; the step then holds 4 s after its
		// zero check (rebuild_stall_pre_ms), pinned unless the control.
		if err := setParam(a, "zscan_stall_ms", "3000"); err != nil {
			check(&ok, label+": set zscan_stall_ms", false, err.Error())
			return
		}
		defer func() { _ = setParam(a, "zscan_stall_ms", "0") }()
		defer func() { _ = setParam(a, "rebuild_stall_pre_ms", "0") }()
		d0, ps0, st0 := counter("zscan_done"), counter("zscan_passes"), counter("zscan_stopped")
		fr0, kp0 := counter("zscan_freed_blocks"), counter("zscan_kept_blocks")
		if err := punch(31*mib, 64*1024); err != nil { // the trigger: no peer
			check(&ok, label+": the trigger punch", false, err.Error())
			return
		}
		mark(31*mib, 64*1024)
		if err := setParam(a, "rebuild_stall_pre_ms", "4000"); err != nil {
			check(&ok, label+": set rebuild_stall_pre_ms", false, err.Error())
			return
		}
		deadline := time.Now().Add(30 * time.Second)
		for counter("zscan_passes") == ps0 && time.Now().Before(deadline) {
			time.Sleep(100 * time.Millisecond)
		}
		// Into the step: pinned shows it; the control has no pin to
		// show, and waits out the look's stall instead.
		pinned := int64(0)
		if noPin == "1" {
			time.Sleep(4 * time.Second)
		} else {
			deadline = time.Now().Add(15 * time.Second)
			for pinned == 0 && time.Now().Before(deadline) {
				time.Sleep(100 * time.Millisecond)
				pinned = counter("defrag_pinned")
			}
		}
		// b's whole session -- open, an O_DIRECT write, fsync, close --
		// as one call, timed: with the pin its open waits for the step.
		t0 := time.Now()
		var wr DioWriteResult
		// No fsync: the weakest session, the one most likely to publish
		// nothing the give-back's publish compares.
		resp, e = b.Call("dio_write", DioWriteArgs{Path: img, Offsets: []int64{base + mib}, Stamp: bstamp, Par: 1})
		werr := decodeResult(b.Name, resp, e, &wr)
		waited := time.Since(t0)
		if werr == nil && wr.Failed > 0 {
			werr = fmt.Errorf("%s", wr.FirstError)
		}
		if werr != nil {
			check(&ok, label+": "+b.Name+"'s open-write-close during the step", false, werr.Error())
			return
		}
		deadline = time.Now().Add(120 * time.Second)
		for counter("zscan_done") == d0 && time.Now().Before(deadline) {
			time.Sleep(500 * time.Millisecond)
		}
		kept := true
		for _, c := range []*Client{a, b} {
			var v VerifyBlocksResult
			resp, e := c.Call("verify_blocks", VerifyBlocksArgs{Path: img, Size: size, Direct: true,
				Stamps: []string{stamp, bstamp}, Forbidden: never, Must: []DioMust{{Stamp: bstamp, Offsets: []int64{base + mib}}}})
			if err := decodeResult(c.Name, resp, e, &v); err != nil || v.Valid[bstamp] != len(bset)+1 {
				kept = false
			}
		}
		if kept {
			bset[base+mib] = true
			delete(zeroed, base+mib)
		} else {
			zeroed[base+mib] = true // freed with the range: reads zero now
		}
		info := fmt.Sprintf("pinned during the step %d, %s's open waited %v, pass done %v stopped %v (freed %d kept %d), its write read back on both nodes %v",
			pinned, b.Name, waited.Round(10*time.Millisecond), counter("zscan_done") > d0, counter("zscan_stopped") > st0,
			counter("zscan_freed_blocks")-fr0, counter("zscan_kept_blocks")-kp0, kept)
		if noPin == "1" {
			// Reported, not required: whether a peer's session that
			// stamps nothing can land here depends on what its close
			// publishes; the publish's stamp catches any that stamps.
			fmt.Printf("  INFO: %s control (no pin): %s\n", label, info)
			check(&ok, label+" control: without the pin the peer's open goes straight in", pinned == 0 && waited < 2*time.Second, info)
		} else {
			check(&ok, label+": pinned, the peer's open waited for the step and its write survived the give-back",
				pinned == 1 && waited >= 500*time.Millisecond && kept, info)
		}
	}
	// Pinned first: a pass a peer stops is not queued again for 5 min.
	step("4", "0", 24*mib)
	step("4", "1", 12*mib)
	verify(a, "4: the image after both")
	verify(b, "4: the image after both, on the peer")

	// --- fsck ---
	if err := ensureUnmounted(clients); err != nil {
		return false, fmt.Errorf("unmount before fsck: %w", err)
	}
	var fr FsckResult
	resp, e = a.Call("fsck", FsckArgs{})
	if err := decodeResult(a.Name, resp, e, &fr); err != nil {
		check(&ok, "fsck ran", false, err.Error())
	} else {
		check(&ok, "fsck clean", fr.Clean, fmt.Sprintf("exit %d: %s", fr.ExitCode, fr.Output))
	}
	if ok {
		fmt.Printf("PASS: zero-scan: zeroed under the peer, given back after it left, the same on both nodes\n")
	}
	return ok, nil
}
