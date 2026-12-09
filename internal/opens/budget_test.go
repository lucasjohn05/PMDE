package opens

import (
	"strings"
	"testing"

	"github.com/lucasjohn05/pmde/internal/divergence"
)

func TestConnectionBudget(t *testing.T) {
	// 154 + 32 sessions + pmde's 4 + 10 reserved = 200: the most allowed.
	if _, err := ParseConfig([]byte("series: [KXA]\nmax_concurrent: 154\n")); err != nil {
		t.Fatalf("154: %v", err)
	}
	_, err := ParseConfig([]byte("series: [KXA]\nmax_concurrent: 155\n"))
	if err == nil || !strings.Contains(err.Error(), "201, over Kalshi's 200") {
		t.Fatalf("155: got %v, want the budget error", err)
	}
}

// pmde's pairs must fit its allowance in the budget.
func TestPairsWithinPMDEAllowance(t *testing.T) {
	pairs, err := divergence.LoadPairs("../../pairs.yaml")
	if err != nil {
		t.Fatal(err)
	}
	markets := map[string]bool{}
	for _, p := range pairs {
		markets[p.Kalshi] = true
	}
	if len(markets) > PMDEConnections {
		t.Fatalf("pairs.yaml has %d Kalshi markets, one connection each; PMDEConnections allows %d", len(markets), PMDEConnections)
	}
}
