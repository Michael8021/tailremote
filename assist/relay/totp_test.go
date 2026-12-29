package main

import (
	"testing"
	"time"
)

func TestTOTP(t *testing.T) {
	// RFC 6238, appendix B, the last six digits.
	key := []byte("12345678901234567890")
	for at, want := range map[int64]string{59: "287082", 1111111109: "081804", 1234567890: "005924", 20000000000: "353130"} {
		if got := totpCode(key, at/totpPeriod); got != want {
			t.Errorf("%d: %s", at, got)
		}
	}

	now := time.Unix(1234567890, 0)
	period := now.Unix() / totpPeriod
	c := &totp{key: key}
	for _, away := range []int64{-2, 2} {
		if c.check(totpCode(key, period+away), now) {
			t.Error("accepted from another time: ", away)
		}
	}
	if c.check("", now) || !c.check(totpCode(key, period), now) {
		t.Fatal("wrong answer")
	}
	if c.check(totpCode(key, period), now) || c.check(totpCode(key, period-1), now) {
		t.Fatal("accepted twice")
	}
	if !c.check(totpCode(key, period+1), now) {
		t.Fatal("the next code was refused")
	}

	made, err := parseTOTPKey(newTOTPKey() + "\n")
	if err != nil || len(made) != 20 {
		t.Fatal(made, err)
	}
	for _, bad := range []string{"", "ABCDEFGH", "$2a$12$abcdefghijklmnopqrstuv"} {
		if _, err := parseTOTPKey(bad); err == nil {
			t.Error("accepted as a key: ", bad)
		}
	}
}
