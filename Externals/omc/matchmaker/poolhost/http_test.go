// A disposable loopback process for kit-mm. Accept only a test fixture's
// public verification material via stdin, with no admin routes on the wire.
// SPDX-License-Identifier: MIT OR Apache-2.0
package poolhost

import (
	"crypto/ed25519"
	"encoding/json"
	"fmt"
	"io"
	"net/http/httptest"
	"os"
	"testing"
	"time"
)

func TestKitHTTP(t *testing.T) {
	if os.Args[len(os.Args)-1] != "kit-http" {
		t.Skip("kit-mm subprocess only")
	}
	var cfg struct {
		Path   string
		Owners map[string]string
		Keys   map[string]ed25519.PublicKey
	}
	if err := json.NewDecoder(os.Stdin).Decode(&cfg); err != nil {
		t.Fatal(err)
	}
	h := &host{path: cfg.Path, owners: cfg.Owners, keys: cfg.Keys,
		now: func() int64 { return time.Now().UnixMilli() }}
	server := httptest.NewServer(h)
	defer server.Close()
	fmt.Println(server.URL)
	// Exit on the parent's EOF even if it dies before its planned kill.
	io.Copy(io.Discard, os.Stdin)
}
