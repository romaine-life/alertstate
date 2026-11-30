package alertstate

import "testing"

// The house's catalog is its monitors and each PC job that has reported, named for its
// PC; another source, or a malformed ID, is not a job of a PC.
func TestHouseCatalog(t *testing.T) {
	c := HouseCatalog(map[string]Source{"home-sync/upstairspc": {}, "event-logs/nelsonpc": {}, "alerts/treadmill": {}, "lights/hubitat": {}, "home-sync/": {}, "home-sync/a/b": {}, "at-update/nelsonpc": {}})
	want := []SourceSpec{HouseSources[0], HouseSources[1], HouseSources[2], HouseSources[3],
		{ID: "alerts/treadmill", Name: "Alerts · treadmill"}, {ID: "event-logs/nelsonpc", Name: "Event logs · nelsonpc"}, {ID: "home-sync/upstairspc", Name: "Home sync · upstairspc"}}
	if len(c.Sources) != len(want) {
		t.Fatal(c.Sources)
	}
	for i := range want {
		if c.Sources[i] != want[i] {
			t.Fatal(i, c.Sources[i])
		}
	}
	if len(HouseCatalog(nil).Sources) != len(HouseSources) {
		t.Fatal("no state")
	}
}
