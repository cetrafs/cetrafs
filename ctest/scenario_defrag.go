package main

import (
	"fmt"
	"strings"
	"time"
)

// RunDefragYield: the background defrag must not lock a peer out of a
// file it is merely tidying.
//
// The janitor relocates a fragmented file under the file's whole-file
// lock, taken exactly as a write-open takes it, and holds it for the
// whole pass -- minutes for a large image. A peer's open meanwhile
// fails ETXTBSY: on a default mount a VM stopped on one host cannot be
// started on another until a background optimisation finishes. Seen in
// fstrim-pool as reads of a just-written file refused for over 10 s.
//
// The scenario fragments a file on a (blocks written in reverse order),
// slows the move with defrag_step_delay_ms so it is caught in flight,
// then opens the file on b. The open must succeed, the move must step
// aside, and the data must read back whole. The same open again while
// the move sits in one of its brakes' pauses (2 s each, forced): the
// pause polls for the peer's ask, and a deaf pause is the control. A
// real writer is the control the other way: while a holds the file open
// for write, b's open must still be refused, and promptly.
func RunDefragYield(clients []*Client, baseDir string) (bool, error) {
	if len(clients) < 2 {
		return false, fmt.Errorf("defrag-yield needs at least 2 clients")
	}
	a, b := clients[0], clients[1]
	stepDelaySet := false
	// The janitor's gates as they were before it went off by default and
	// rare (1 GiB, 1024 extents, an hour between passes): this scenario's
	// 32 MiB file never qualified, and the move it waits for never began.
	// The module's auto_defrag switch on as well: it is off by default
	// and gates every volume, so the per-volume control the scenario
	// flips below does nothing without it.
	// The same gates the kernel suites take (ct_janitor_old_gates); the
	// release defaults go back at the end. Alignment off too: on a device
	// with a minimum I/O size each file writes into its own reserved
	// run, so the interleaved write below comes out contiguous and there
	// is nothing to move (the defrag suites pin it the same way).
	oldGates := [][2]string{{"auto_defrag_min_extents", "4"}, {"auto_defrag_min_mib", "0"},
		{"auto_defrag_max_avg_kib", "0"}, {"auto_defrag_interval_secs", "0"}, {"alloc_align_blocks", "1"}, {"auto_defrag", "1"}}
	var restoreGates [][2]string
	defer func() {
		for _, g := range restoreGates {
			_ = callOK(a, "mod_param", ModParamArgs{Name: g[0], Value: g[1]})
		}
	}()
	for _, g := range oldGates {
		var r ModParamResult
		resp, e := a.Call("mod_param", ModParamArgs{Name: g[0], Value: g[1]})
		if err := decodeResult(a.Name, resp, e, &r); err != nil {
			return false, fmt.Errorf("%s: %s: %w", a.Name, g[0], err)
		}
		restoreGates = append(restoreGates, [2]string{g[0], r.Prev})
	}
	defer func() {
		if stepDelaySet {
			_ = callOK(a, "set_control", SetControlArgs{Key: "defrag_auto_enabled", Value: "on"})
			_ = callOK(a, "mod_param", ModParamArgs{Name: "defrag_step_delay_ms", Value: "0"})
			_ = callOK(a, "mod_param", ModParamArgs{Name: "defrag_ignore_yield", Value: "0"})
			_ = callOK(b, "mod_param", ModParamArgs{Name: "lock_yield_wait_ms", Value: "10000"})
		}
		if uerr := ensureUnmounted(clients); uerr != nil {
			fmt.Printf("WARNING: cleanup unmount failed: %v\n", uerr)
		}
	}()
	if err := ensureUnmounted(clients); err != nil {
		return false, err
	}
	if err := mountAllDefault(clients); err != nil {
		return false, err
	}
	const (
		mib   = int64(1) << 20
		stamp = "DEFRAG-Y"
	)
	dir := baseDir + "/defrag-yield"
	size := 32 * mib
	fmt.Printf("=== defrag-yield: a peer's open vs a background move, %s <-> %s ===\n", a.Name, b.Name)
	ok := true
	if err := callOK(a, "mkdir", MkdirArgs{Path: dir}); err != nil {
		return false, fmt.Errorf("setup mkdir %s: %w", dir, err)
	}
	if err := callOK(a, "mod_param", ModParamArgs{Name: "defrag_step_delay_ms", Value: "200"}); err != nil {
		return false, fmt.Errorf("%s: defrag_step_delay_ms: %w", a.Name, err)
	}
	stepDelaySet = true

	// Ascending, but written alongside a second file: the two
	// interleave on the device, so the file is dense (defrag declines
	// anything else) and made of many short extents.
	n := size / dioBlock
	offs := make([]int64, n)
	for i := range offs {
		offs[i] = int64(i) * dioBlock
	}
	pinned := func(c *Client) int64 {
		v, err := infoCounter(c, "defrag_pinned")
		if err != nil {
			return -1
		}
		return v
	}
	waitPinned := func(want int64, limit time.Duration) bool {
		for t := time.Now(); time.Since(t) < limit; time.Sleep(100 * time.Millisecond) {
			if pinned(a) == want {
				return true
			}
		}
		return false
	}
	// fragmented writes a fresh fragmented file on a and waits for a's
	// janitor to be moving it.
	fragmented := func(path string) error {
		// The janitor stays off while both files are written: the pad
		// is as fragmented as the file, and since sparse files are
		// moved too (4237c76) its own pass would be the one pinned --
		// defrag_pinned is the mount's, not the file's. It is then
		// switched on and handed this file alone, by a writer's close.
		if err := callOK(a, "set_control", SetControlArgs{Key: "defrag_auto_enabled", Value: "off"}); err != nil {
			return err
		}
		if !waitPinned(0, 5*time.Minute) {
			return fmt.Errorf("an earlier move is still pinned (defrag_pinned=%d)", pinned(a))
		}
		if err := callOK(a, "write_at", WriteAtArgs{Path: path, Offset: 0, Size: 0, Create: true}); err != nil {
			return err
		}
		pad := path + ".pad"
		var bg DioWriteResult
		resp, e := a.Call("dio_write", DioWriteArgs{Path: pad, Offsets: offs[1:], Stamp: "PAD", Par: 1, Create: true, Background: true})
		if err := decodeResult(a.Name, resp, e, &bg); err != nil {
			return fmt.Errorf("starting %s: %w", pad, err)
		}
		var wr DioWriteResult
		resp, e = a.Call("dio_write", DioWriteArgs{Path: path, Offsets: offs, Stamp: stamp, Par: 1, Fsync: true})
		if err := decodeResult(a.Name, resp, e, &wr); err != nil || wr.Failed > 0 {
			return fmt.Errorf("writing %s: %v (%d failed)", path, err, wr.Failed)
		}
		var bw DioWriteResult
		resp, e = a.Call("dio_wait", DioWaitArgs{Job: bg.Job, TimeoutSecs: 300})
		if err := decodeResult(a.Name, resp, e, &bw); err != nil || !bw.Done {
			return fmt.Errorf("waiting for %s: %v (done %v)", pad, err, bw.Done)
		}
		if err := callOK(a, "set_control", SetControlArgs{Key: "defrag_auto_enabled", Value: "on"}); err != nil {
			return err
		}
		var wh OpenHoldResult
		resp, e = a.Call("open_hold", OpenHoldArgs{Path: path, Mode: "rdwr"})
		if err := decodeResult(a.Name, resp, e, &wh); err != nil {
			return fmt.Errorf("open_hold rdwr %s: %w", path, err)
		}
		if err := callOK(a, "close", CloseArgs{Handle: wh.Handle}); err != nil {
			return fmt.Errorf("close %s: %w", path, err)
		}
		if !waitPinned(1, 60*time.Second) {
			return fmt.Errorf("defrag_pinned=%d 60 s after writing %s -- the move never started", pinned(a), path)
		}
		return nil
	}
	setParam := func(c *Client, name, v string) error {
		return callOK(c, "mod_param", ModParamArgs{Name: name, Value: v})
	}

	// 1. b opens the file mid-move: twice as negative controls, then for real.
	cases := []struct {
		label        string
		node         *Client
		param, value string
		wantOpen     bool
	}{
		{"control: a peer that does not ask (the old open) is refused", b, "lock_yield_wait_ms", "0", false},
		{"control: a move that ignores the ask keeps the peer out", a, "defrag_ignore_yield", "1", false},
		{"1: the peer's open gets the file from a background move", nil, "", "", true},
	}
	for ci, k := range cases {
		path := fmt.Sprintf("%s/img%d", dir, ci)
		if err := fragmented(path); err != nil {
			check(&ok, "setup: "+a.Name+"'s janitor is moving the file", false, err.Error())
			return ok, nil
		}
		if k.node != nil {
			if err := setParam(k.node, k.param, k.value); err != nil {
				return false, fmt.Errorf("%s: %s=%s: %w", k.node.Name, k.param, k.value, err)
			}
		}
		y0, _ := infoCounter(a, "defrag_yields")
		t0 := time.Now()
		var h OpenHoldResult
		resp, e := b.Call("open_hold", OpenHoldArgs{Path: path, Mode: "rdonly"})
		oerr := decodeResult(b.Name, resp, e, &h)
		waited := time.Since(t0).Round(10 * time.Millisecond)
		if k.node != nil {
			def := "0"
			if k.param == "lock_yield_wait_ms" {
				def = "10000"
			}
			_ = setParam(k.node, k.param, def)
		}
		if !k.wantOpen {
			if oerr == nil {
				_ = callOK(b, "close", CloseArgs{Handle: h.Handle})
			}
			check(&ok, fmt.Sprintf("%s (%s)", k.label, waited), oerr != nil && strings.Contains(oerr.Error(), "text file busy"),
				fmt.Sprintf("the open returned %v -- the move had stepped aside anyway, so case 1 proves nothing", oerr))
			waitPinned(0, 5*time.Minute)
			continue
		}
		check(&ok, fmt.Sprintf("%s (in %s)", k.label, waited), oerr == nil, fmt.Sprint(oerr))
		if oerr != nil {
			waitPinned(0, 5*time.Minute)
			continue
		}
		y1, _ := infoCounter(a, "defrag_yields")
		check(&ok, "1: the move stepped aside", y1 == y0+1 && waitPinned(0, 10*time.Second),
			fmt.Sprintf("defrag_yields %d -> %d, defrag_pinned=%d on %s", y0, y1, pinned(a), a.Name))
		var v VerifyBlocksResult
		resp, e = b.Call("verify_blocks", VerifyBlocksArgs{Path: path, Size: size, Direct: true, Stamps: []string{stamp},
			Forbidden: "DEFRAG-NEVER", Must: []DioMust{{Stamp: stamp, Offsets: offs}}})
		if err := decodeResult(b.Name, resp, e, &v); err != nil {
			check(&ok, "1: the peer reads the file whole", false, err.Error())
		} else {
			check(&ok, "1: the peer reads the file whole", v.Missing == 0 && v.Garbage == 0 && v.Zero == 0 &&
				v.Valid[stamp] == int(n), fmt.Sprintf("valid %v zero %d missing %d garbage %d; %s",
				v.Valid, v.Zero, v.Missing, v.Garbage, strings.Join(v.Details, "; ")))
		}
		if err := callOK(b, "close", CloseArgs{Handle: h.Handle}); err != nil {
			return false, fmt.Errorf("%s: close: %w", b.Name, err)
		}
	}
	// 3. The peer asks during one of the brakes' pauses
	// (cetrafs_defrag_throttle()): a budget of 1 request a second makes
	// every pause the 2 s cap. The pause polls the record for the
	// peer's YIELD, so the open is answered at once; the control's deaf
	// pause sleeps it out first. Both load tests are off: either one
	// stretches a pause to the floor's time, up to 30 s, and a deaf pause
	// that long outlasts the peer's 10 s wait -- the backoff did, on a
	// release run whose array was slower for a moment than the pass had
	// learnt it.
	stepUs := func() int64 {
		v, _ := infoCounter(a, "defrag_step_us")
		return v
	}
	brakeParams := [][2]string{{"auto_defrag_max_iops", "1"}, {"auto_defrag_busy_pct", "0"}, {"auto_defrag_backoff_pct", "0"}}
	defer func() {
		_ = setParam(a, "auto_defrag_max_iops", "0")
		_ = setParam(a, "auto_defrag_busy_pct", "5")
		_ = setParam(a, "auto_defrag_backoff_pct", "200")
		_ = setParam(a, "defrag_pause_deaf", "0")
	}()
	for pi, deaf := range []string{"1", "0"} {
		for _, g := range brakeParams {
			if err := setParam(a, g[0], g[1]); err != nil {
				return false, fmt.Errorf("%s: %s: %w", a.Name, g[0], err)
			}
		}
		if err := setParam(a, "defrag_pause_deaf", deaf); err != nil {
			return false, fmt.Errorf("%s: defrag_pause_deaf: %w", a.Name, err)
		}
		path := fmt.Sprintf("%s/pause%d", dir, pi)
		s0 := stepUs()
		if err := fragmented(path); err != nil {
			check(&ok, "setup: "+a.Name+"'s janitor is moving the file", false, err.Error())
			return ok, nil
		}
		inPause := false
		for t := time.Now(); time.Since(t) < 60*time.Second; time.Sleep(20 * time.Millisecond) {
			if stepUs() != s0 {
				inPause = pinned(a) == 1
				break
			}
		}
		if !inPause {
			check(&ok, "setup: the move was caught in a pause", false, fmt.Sprintf("defrag_step_us %d -> %d, pinned %d", s0, stepUs(), pinned(a)))
			return ok, nil
		}
		t0 := time.Now()
		var h OpenHoldResult
		resp, e := b.Call("open_hold", OpenHoldArgs{Path: path, Mode: "rdonly"})
		oerr := decodeResult(b.Name, resp, e, &h)
		waited := time.Since(t0)
		if oerr == nil {
			_ = callOK(b, "close", CloseArgs{Handle: h.Handle})
		}
		_ = setParam(a, "defrag_pause_deaf", "0")
		_ = setParam(a, "auto_defrag_max_iops", "1000000")
		if deaf == "1" {
			check(&ok, fmt.Sprintf("3 control: a deaf pause keeps the peer waiting (%s)", waited.Round(10*time.Millisecond)),
				oerr == nil && waited > 1200*time.Millisecond,
				fmt.Sprintf("err %v after %s -- something other than the pause's poll answered it", oerr, waited))
		} else {
			check(&ok, fmt.Sprintf("3: the peer's open during a pause is answered (in %s)", waited.Round(10*time.Millisecond)),
				oerr == nil && waited < 900*time.Millisecond, fmt.Sprintf("err %v after %s", oerr, waited))
		}
		waitPinned(0, 5*time.Minute)
	}

	img := dir + "/img2"

	// 2. Control: a real writer still refuses the peer, promptly.
	var h OpenHoldResult
	resp, e := a.Call("open_hold", OpenHoldArgs{Path: img, Mode: "rdwr"})
	if err := decodeResult(a.Name, resp, e, &h); err != nil {
		return false, fmt.Errorf("%s: open_hold rdwr: %w", a.Name, err)
	}
	t0 := time.Now()
	var h2 OpenHoldResult
	resp, e = b.Call("open_hold", OpenHoldArgs{Path: img, Mode: "rdonly"})
	oerr := decodeResult(b.Name, resp, e, &h2)
	waited := time.Since(t0)
	if oerr == nil {
		_ = callOK(b, "close", CloseArgs{Handle: h2.Handle})
	}
	check(&ok, fmt.Sprintf("2: a writer on %s still refuses %s's open (in %s)", a.Name, b.Name, waited.Round(10*time.Millisecond)),
		oerr != nil && strings.Contains(oerr.Error(), "text file busy") && waited < 3*time.Second,
		fmt.Sprintf("err %v after %s", oerr, waited))
	if err := callOK(a, "close", CloseArgs{Handle: h.Handle}); err != nil {
		return false, fmt.Errorf("%s: close: %w", a.Name, err)
	}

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
		fmt.Printf("PASS: defrag-yield: a background move steps aside for a peer's open\n")
	}
	return ok, nil
}
