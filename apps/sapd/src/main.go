// sapd: On-device Apple SAP (Mescal) signing daemon for TB322FC iPadOS 27.2.1 (24B156).
// Uses ipatool v2.7.0's internal/sap engine (macOS CoreFP under Unicorn 2.1.4 x86->arm64).
package main

import (
	"context"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"

	"github.com/majd/ipatool/v2/internal/sap"
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 0x45, 0x4c, 0x44, 0x45, 0x4e}, // 0x02 + "ELDEN"
}

var (
	mu         sync.Mutex
	signer     sap.ActionSigner
	lastErr    string
	signCount  atomic.Uint64
	errorCount atomic.Uint64
)

// get returns a live signer, (re)building it if needed. The SAP setup handshake talks to Apple
// (s.mzstatic.com + fpinit.itunes.apple.com), so early-boot calls before Wi-Fi/unlock can fail
// transiently; callers retry lazily on /sign.
func get() (sap.ActionSigner, error) {
	mu.Lock()
	defer mu.Unlock()
	if signer != nil {
		return signer, nil
	}
	s, err := sap.NewSigner(context.Background(), config)
	if err != nil {
		lastErr = err.Error()
		return nil, err
	}
	signer = s
	lastErr = ""
	return signer, nil
}

func drop() {
	mu.Lock()
	if signer != nil {
		_ = signer.Close()
		signer = nil
	}
	mu.Unlock()
}

func sign(body []byte) ([]byte, error) {
	s, err := get()
	if err != nil {
		return nil, err
	}
	sig, err := s.Sign(body)
	if err != nil {
		// Engine or session may be stale after network sleep/wake; rebuild once and retry.
		drop()
		s, err2 := get()
		if err2 != nil {
			return nil, err2
		}
		return s.Sign(body)
	}
	return sig, nil
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	// Cap body at 1 MiB to avoid runaway memory use on loopback.
	body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		errorCount.Add(1)
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	sig, err := sign(body)
	if err != nil {
		errorCount.Add(1)
		log.Printf("sapd: sign(%d bytes) failed: %v", len(body), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	signCount.Add(1)
	log.Printf("sapd: sign(%d bytes) -> signature %d bytes", len(body), len(sig))
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func handleHealth(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet {
		http.Error(w, "GET only", http.StatusMethodNotAllowed)
		return
	}
	mu.Lock()
	ready := signer != nil
	lerr := lastErr
	mu.Unlock()
	cacheDir, _ := os.UserCacheDir()
	resp := map[string]any{
		"ok":         true,
		"ready":      ready,
		"sap_ver":    config.Version,
		"sign_count": signCount.Load(),
		"err_count":  errorCount.Load(),
		"last_error": lerr,
		"cache_dir":  filepath.Join(cacheDir, "ipatool", "sap", "apple-assets-v2"),
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(resp)
}

func configureHome() {
	if v := os.Getenv("ELDEN_SAPD_HOME"); v != "" {
		_ = os.Setenv("HOME", v)
		return
	}
	// Prefer sibling sapd-home (e.g. /private/var/elden-sapd/sapd-home) when present,
	// or fall back to /private/var/elden-sapd/sapd-home on device if that directory exists.
	candidates := []string{}
	if exe, err := os.Executable(); err == nil {
		candidates = append(candidates, filepath.Join(filepath.Dir(exe), "sapd-home"))
	}
	candidates = append(candidates, "/private/var/elden-sapd/sapd-home")
	for _, home := range candidates {
		if _, err := os.Stat(filepath.Join(home, "Library", "Caches", "ipatool", "sap", "apple-assets-v2")); err == nil {
			_ = os.Setenv("HOME", home)
			log.Printf("sapd: using asset cache HOME=%s", home)
			return
		}
	}
	// If running on-device with sibling sapd-home dir created (even empty), point HOME there
	// so ipatool can self-bootstrap and persist CoreFP assets on /private/var APFS.
	for _, home := range candidates {
		if st, err := os.Stat(home); err == nil && st.IsDir() {
			_ = os.Setenv("HOME", home)
			log.Printf("sapd: using writable HOME=%s (will bootstrap CoreFP cache if missing)", home)
			return
		}
	}
}

func main() {
	log.SetOutput(os.Stderr)
	configureHome()

	// Warm signer asynchronously so HTTP listener comes up immediately at boot
	// (even before Wi-Fi joins or device unlocks). First /sign retries lazily if needed.
	go func() {
		if _, err := get(); err != nil {
			log.Printf("sapd: initial warmup deferred (will retry on first /sign): %v", err)
		} else {
			log.Printf("sapd: signer ready (SAP v%d)", config.Version)
		}
	}()

	http.HandleFunc("/sign", handleSign)
	http.HandleFunc("/health", handleHealth)

	addr := os.Getenv("SAPD_ADDR")
	if addr == "" {
		addr = "127.0.0.1:8099"
	}
	log.Printf("sapd: listening on %s", addr)
	log.Fatal(http.ListenAndServe(addr, nil))
}
