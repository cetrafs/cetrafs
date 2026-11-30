package main

import (
	"syscall"
	"testing"
)

// The second-writer exception of ns-fuzz's errno oracle: scoped to a file
// op's ESTALE/EUCLEAN under nofilelock, and only as good as the kernel's
// own count of the refusals behind it.
func TestNsFuzzTwoWriterScope(t *testing.T) {
	for _, c := range []struct {
		filelock bool
		op       string
		errno    syscall.Errno
		want     bool
	}{
		{false, "hwrite", syscall.ESTALE, true},
		{false, "write", syscall.EUCLEAN, true},
		{false, "release", syscall.ESTALE, true},
		{true, "hwrite", syscall.ESTALE, false},  // the lock makes a second writer impossible
		{false, "mkdir", syscall.EUCLEAN, false}, // not a file op
		{false, "symlink", syscall.ESTALE, false},
		{false, "write", syscall.EIO, false},
		{false, "write", 0, false},
	} {
		if got := nsFuzzTwoWriter(c.filelock, c.op, int(c.errno)); got != c.want {
			t.Errorf("nsFuzzTwoWriter(filelock=%v, %s, %v) = %v, want %v", c.filelock, c.op, c.errno, got, c.want)
		}
	}
}

func TestNsFuzzRefusalVerdict(t *testing.T) {
	d := func(stale, loss, corr int64) map[string]int64 {
		return map[string]int64{"deferred_stale_sets": stale, "deferred_window_losses": loss, "corruptions": corr}
	}
	for _, c := range []struct {
		name            string
		refused         int
		d               map[string]int64
		backed, marksOK bool
	}{
		{"quiet node", 0, d(0, 0, 0), true, true},
		{"dropped set behind an ESTALE", 1, d(1, 0, 0), true, true},
		{"window loss behind a run of EUCLEANs", 9, d(0, 1, 1), true, true},
		// The negative controls: what the check exists to catch.
		{"ESTALE the kernel never counted", 1, d(0, 0, 0), false, true},
		{"damage marked for another reason", 0, d(0, 0, 1), true, false},
		{"more marks than refusals", 3, d(2, 1, 2), true, false},
	} {
		b, m := nsFuzzRefusalVerdict(c.refused, c.d)
		if b != c.backed || m != c.marksOK {
			t.Errorf("%s: got backed=%v marksOK=%v, want %v %v", c.name, b, m, c.backed, c.marksOK)
		}
	}
}

// The kernel's refusal lines, verbatim from a cluster run and from the
// source's formats, against the lines that must NOT count as one.
func TestNsFuzzRefusedInos(t *testing.T) {
	log := `[333696.227295] cetrafs: ino=77: tree block 138471 changed on the device since this node held it back -- another node wrote the file; its 1 unwritten tree block(s) are dropped, not written over that
[333696.228665] cetrafs: inode 78: stat publish overwrote stamp c361465c870b from node 0 -- refetching this node's extent map
[263816.691611] cetrafs: ino=95: another node wrote the file while this node's tree flush was landing -- a write may be lost; the file is marked damaged (fsck.cetra)
[263816.691616] cetrafs: dm-6: ino=96 is damaged -- refusing every write to it until it is repaired
[263816.692278] cetrafs: ino=20: another node (1) published the file's extent map after this node's pending one was built -- this node's is dropped, not published over theirs
[1.0] cetrafs: ino=31: the file was deleted and its number reused since this node held its tree blocks back; its 2 unwritten tree block(s) are dropped
[1.0] cetrafs: lock release: ino=32 another node wrote the file since this close failed -- its record is not published over theirs
[263720.682152] cetrafs: ino=55 open-boundary refresh refused: -116
[1.0] cetrafs: fallocate: ino=14 is open on another node -- refusing to rewrite its map
[1.0] cetrafs: lock release: ino=33 extent-tree blocks not durable (-5) -- leaving the record unpublished
`
	got := nsFuzzRefusedInos(log)
	for _, ino := range []uint64{77, 95, 96, 20, 31, 32} {
		if !got[ino] {
			t.Errorf("ino %d: a refusal line not recognised", ino)
		}
	}
	for _, ino := range []uint64{78, 55, 14, 33} {
		if got[ino] {
			t.Errorf("ino %d: counted as a refusal, is not one", ino)
		}
	}
}
