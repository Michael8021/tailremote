package main

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha1" // What authenticator apps use (RFC 6238).
	"crypto/subtle"
	"encoding/base32"
	"encoding/binary"
	"errors"
	"fmt"
	"strings"
	"sync"
	"time"
)

const totpPeriod = 30

var keyEncoding = base32.StdEncoding.WithPadding(base32.NoPadding)

// totp checks the codes of an authenticator app.
type totp struct {
	key  []byte
	mu   sync.Mutex
	used int64 // The newest period whose code was used. Guarded by mu.
}

func newTOTPKey() string {
	b := make([]byte, 20)
	_, _ = rand.Read(b)
	return keyEncoding.EncodeToString(b)
}

func parseTOTPKey(text string) ([]byte, error) {
	key, err := keyEncoding.DecodeString(strings.TrimSpace(text))
	if err != nil {
		return nil, err
	}
	if len(key) < 16 {
		return nil, errors.New("too short")
	}
	return key, nil
}

func totpCode(key []byte, period int64) string {
	mac := hmac.New(sha1.New, key)
	_ = binary.Write(mac, binary.BigEndian, period)
	sum := mac.Sum(nil)
	at := sum[len(sum)-1] & 15
	return fmt.Sprintf("%06d", binary.BigEndian.Uint32(sum[at:])&0x7fffffff%1000000)
}

// check lets clocks be one period apart, and takes each code only once.
func (t *totp) check(code string, now time.Time) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	current := now.Unix() / totpPeriod
	for period := max(current-1, t.used+1); period <= current+1; period++ {
		if subtle.ConstantTimeCompare([]byte(code), []byte(totpCode(t.key, period))) == 1 {
			t.used = period
			return true
		}
	}
	return false
}
