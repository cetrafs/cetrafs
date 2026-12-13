package main

import (
	"fmt"
	"math/rand"
	"strings"
)

// RunMixedUnit: two nodes on one volume with different sparse units.
//
// sparse_unit= is per node: with a peer live it applies to that node
// only and is not stored on the volume (kmod/fs.c
// cetrafs_sb_unit_settle()), so one node may allocate and convert in
// 64 KiB units while another uses 512 KiB, in the same files. A node's
// 512 KiB unit then spans 64 KiB units the other node already allocated
// or converted, and the reverse. What only two nodes can show, in the
// default lock mode, writers taking turns:
//
//  1. setup: a runs 64 KiB, b 512 KiB, the volume stores neither;
//  2. rounds a, b, a, b: each writes scattered 4 KiB blocks into a thin
//     image (first writes into holes: sparse units) and a preallocated
//     one (first writes into preallocated space: conversions widened to
//     the unit), and the OTHER node then reads both back -- every block
//     its last writer's, every block never written zero;
//  3. both at once, each in its own image of the pair, then swapped;
//  4. both images read back on both nodes, buffered and direct;
//  5. fsck clean.
//
// Each round asserts it exercised what it is about: the writer's
// sparse-unit allocations (thin) and widened conversions (preallocated)
// moved, at that writer's unit. No negative control: no knob makes a
// node judge with the other's unit; what would catch a wrong judgement
// -- a block of the other node's zeroed, or never-written space reading
// as data -- is the read-back, whose detection the direct-write and
// zero-scan scenarios prove with their controls.
func RunMixedUnit(clients []*Client, baseDir string) (bool, error) {
	if len(clients) < 2 {
		return false, fmt.Errorf("mixed-unit needs at least 2 clients")
	}
	a, b := clients[0], clients[1]
	defer func() {
		if uerr := ensureUnmounted(clients); uerr != nil {
			fmt.Printf("WARNING: cleanup unmount failed: %v\n", uerr)
		}
	}()
	if err := ensureUnmounted(clients); err != nil {
		return false, err
	}
	// The test override would replace both units: off on both, as found after.
	for _, c := range clients {
		if err := callOK(c, "mod_param", ModParamArgs{Name: "convert_unit_blocks", Value: "0"}); err != nil {
			return false, fmt.Errorf("%s: convert_unit_blocks: %w", c.Name, err)
		}
	}

	const (
		mib   = int64(1) << 20
		size  = 64 * mib
		never = "MIXUNIT-NEVER-WRITTEN"
	)
	ok := true
	fmt.Printf("=== mixed-unit: 64 KiB and 512 KiB sparse units on one volume, %s <-> %s ===\n", a.Name, b.Name)

	// --- 1. a 64 KiB, b 512 KiB; b mounts with a live, so nothing is stored ---
	mount := func(c *Client, unit string) error {
		resp, err := c.Call("mount", MountArgs{SparseUnit: unit})
		return decodeResult(c.Name, resp, err, nil)
	}
	if err := mount(a, ""); err != nil {
		return false, fmt.Errorf("%s: mount: %w", a.Name, err)
	}
	ua, err := infoCounter(a, "sparse_unit_blocks")
	if err != nil {
		return false, err
	}
	// a took its unit from the device or the volume; b gets the other.
	var want int64
	bopt := "512"
	switch ua {
	case 16:
		want = 128
	case 128:
		want, bopt = 16, "64"
	default:
		return false, fmt.Errorf("setup: %s's unit is %d blocks, neither 64 KiB nor 512 KiB", a.Name, ua)
	}
	if err := mount(b, bopt); err != nil {
		return false, fmt.Errorf("%s: mount sparse_unit=%s: %w", b.Name, bopt, err)
	}
	ub, _ := infoCounter(b, "sparse_unit_blocks")
	src := infoString(b, "sparse_unit_source")
	va, _ := infoCounter(a, "sparse_unit_volume_blocks")
	vb, _ := infoCounter(b, "sparse_unit_volume_blocks")
	check(&ok, fmt.Sprintf("1: %s runs %d KiB units, %s %d KiB (sparse_unit=%s), the volume stores neither",
		a.Name, ua*4, b.Name, want*4, bopt),
		ub == want && strings.Contains(src, "sparse_unit=") && va == 0 && vb == 0,
		fmt.Sprintf("%s unit %d source %q; volume says %d on %s, %d on %s", b.Name, ub, src, va, a.Name, vb, b.Name))
	if ub != want {
		return false, fmt.Errorf("setup: the two nodes do not run different units")
	}
	unitOf := map[*Client]int64{a: ua, b: ub}

	dir := baseDir + "/mixed-unit"
	if err := callOK(a, "mkdir", MkdirArgs{Path: dir}); err != nil {
		return false, fmt.Errorf("setup mkdir %s: %w", dir, err)
	}
	thin := dir + "/thin.img"
	pre := dir + "/prealloc.img"
	if err := callOK(a, "write_at", WriteAtArgs{Path: thin, Offset: 0, Size: 0, Create: true}); err != nil {
		return false, fmt.Errorf("create %s: %w", thin, err)
	}
	if err := callOK(a, "truncate", TruncateArgs{Path: thin, Size: size}); err != nil {
		return false, fmt.Errorf("truncate %s: %w", thin, err)
	}
	if err := callOK(a, "write_at", WriteAtArgs{Path: pre, Offset: 0, Size: 0, Create: true}); err != nil {
		return false, fmt.Errorf("create %s: %w", pre, err)
	}
	if err := callOK(a, "fallocate", FallocateArgs{Path: pre, Offset: 0, Length: size}); err != nil {
		return false, fmt.Errorf("fallocate %s: %w", pre, err)
	}

	// The oracle: the last stamp written at each block, per image.
	last := map[string]map[int64]string{thin: {}, pre: {}}
	var stamps []string
	verify := func(c *Client, img, label string, direct bool) {
		must := map[string][]int64{}
		for off, s := range last[img] {
			must[s] = append(must[s], off)
		}
		var ml []DioMust
		for s, offs := range must {
			ml = append(ml, DioMust{Stamp: s, Offsets: offs})
		}
		var v VerifyBlocksResult
		resp, e := c.Call("verify_blocks", VerifyBlocksArgs{Path: img, Size: size, Direct: direct,
			Stamps: stamps, Forbidden: never, Must: ml})
		l := fmt.Sprintf("%s: %s on %s (direct=%v)", label, img[strings.LastIndex(img, "/")+1:], c.Name, direct)
		if err := decodeResult(c.Name, resp, e, &v); err != nil {
			check(&ok, l, false, err.Error())
			return
		}
		good := v.Missing == 0 && v.Garbage == 0 && v.Forbidden == 0 && v.Zero == v.Blocks-len(last[img])
		for s, offs := range must {
			good = good && v.Valid[s] == len(offs)
		}
		check(&ok, l, good, fmt.Sprintf("valid %v zero %d (want %d) missing %d garbage %d forbidden %d of %d; %s",
			v.Valid, v.Zero, v.Blocks-len(last[img]), v.Missing, v.Garbage, v.Forbidden, v.Blocks,
			strings.Join(v.Details, "; ")))
	}

	rng := rand.New(rand.NewSource(20261213))
	pick := func(n int) []int64 {
		seen := map[int64]bool{}
		var offs []int64
		for len(offs) < n {
			o := rng.Int63n(size/dioBlock) * dioBlock
			if !seen[o] {
				seen[o] = true
				offs = append(offs, o)
			}
		}
		return offs
	}
	write := func(c *Client, img, stamp string, offs []int64, bg bool) (uint64, error) {
		var wr DioWriteResult
		resp, e := c.Call("dio_write", DioWriteArgs{Path: img, Offsets: offs, Stamp: stamp, Par: 8, Fsync: true, Background: bg})
		if err := decodeResult(c.Name, resp, e, &wr); err != nil {
			return 0, err
		}
		if !bg && wr.Failed > 0 {
			return 0, fmt.Errorf("%d of %d blocks failed, first: %s", wr.Failed, len(offs), wr.FirstError)
		}
		return wr.Job, nil
	}
	record := func(img, stamp string, offs []int64) {
		for _, o := range offs {
			last[img][o] = stamp
		}
	}
	counters := func(c *Client) (int64, int64) {
		su, e1 := infoCounter(c, "sparse_units")
		cw, e2 := infoCounter(c, "convert_units_widened")
		if e1 != nil || e2 != nil {
			check(&ok, "counters on "+c.Name, false, fmt.Sprintf("%v %v", e1, e2))
		}
		return su, cw
	}

	// --- 2. writers in turn ---
	order := []*Client{a, b, a, b}
	for i, w := range order {
		r := clients[0]
		if w == a {
			r = b
		}
		label := fmt.Sprintf("2.%d (%s writes, %d KiB units)", i+1, w.Name, unitOf[w]*4)
		su0, cw0 := counters(w)
		for _, img := range []string{thin, pre} {
			stamp := fmt.Sprintf("MXU-%s-%d-%s", map[bool]string{true: "A", false: "B"}[w == a], i+1,
				map[bool]string{true: "T", false: "P"}[img == thin])
			stamps = append(stamps, stamp)
			offs := pick(96)
			if _, err := write(w, img, stamp, offs, false); err != nil {
				return false, fmt.Errorf("%s: %s writing %s: %w", label, w.Name, img, err)
			}
			record(img, stamp, offs)
		}
		su1, cw1 := counters(w)
		check(&ok, label+": the writer allocated sparse units and widened conversions", su1 > su0 && cw1 > cw0,
			fmt.Sprintf("sparse_units +%d, convert_units_widened +%d", su1-su0, cw1-cw0))
		verify(r, thin, label, true)
		verify(r, pre, label, true)
	}

	// --- 3. both at once, each in its own image, then swapped ---
	for round, pair := range [][2]string{{thin, pre}, {pre, thin}} {
		label := fmt.Sprintf("3.%d (both at once)", round+1)
		type job struct {
			c     *Client
			img   string
			stamp string
			offs  []int64
			id    uint64
		}
		jobs := []*job{{c: a, img: pair[0]}, {c: b, img: pair[1]}}
		for _, j := range jobs {
			j.stamp = fmt.Sprintf("MXU-%s-C%d", map[bool]string{true: "A", false: "B"}[j.c == a], round+1)
			stamps = append(stamps, j.stamp)
			j.offs = pick(128)
			id, err := write(j.c, j.img, j.stamp, j.offs, true)
			if err != nil {
				return false, fmt.Errorf("%s: %s starting: %w", label, j.c.Name, err)
			}
			j.id = id
		}
		for _, j := range jobs {
			var wr DioWriteResult
			resp, e := j.c.Call("dio_wait", DioWaitArgs{Job: j.id, TimeoutSecs: 300})
			if err := decodeResult(j.c.Name, resp, e, &wr); err != nil || !wr.Done || wr.Failed > 0 {
				return false, fmt.Errorf("%s: %s's writes: done %v failed %d err %v %s", label, j.c.Name, wr.Done,
					wr.Failed, err, wr.FirstError)
			}
			record(j.img, j.stamp, j.offs)
		}
		verify(a, thin, label, true)
		verify(b, pre, label, true)
	}

	// --- 4. everything, on both nodes, both ways ---
	for _, c := range clients[:2] {
		for _, img := range []string{thin, pre} {
			for _, direct := range []bool{false, true} {
				verify(c, img, "4: final", direct)
			}
		}
	}

	// --- 5. fsck ---
	if err := ensureUnmounted(clients); err != nil {
		return false, fmt.Errorf("unmount before fsck: %w", err)
	}
	var fr FsckResult
	resp, e := a.Call("fsck", FsckArgs{})
	if err := decodeResult(a.Name, resp, e, &fr); err != nil {
		check(&ok, "5: fsck ran", false, err.Error())
	} else {
		check(&ok, "5: fsck clean", fr.Clean, fmt.Sprintf("exit %d: %s", fr.ExitCode, fr.Output))
	}
	if ok {
		fmt.Printf("PASS: mixed-unit: 64 KiB and 512 KiB units in the same images, every block its writer's\n")
	}
	return ok, nil
}

// infoString reads one "key: value" line of this node's procfs info as text.
func infoString(c *Client, key string) string {
	var pr ProcRawResult
	resp, err := c.Call("proc_raw", ProcRawArgs{Device: c.Device})
	if decodeResult(c.Name, resp, err, &pr) != nil {
		return ""
	}
	for _, l := range strings.Split(pr.Info, "\n") {
		if strings.HasPrefix(l, key+": ") {
			return strings.TrimPrefix(l, key+": ")
		}
	}
	return ""
}
