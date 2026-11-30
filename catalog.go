package alertstate

import (
	"slices"
	"strings"
)

// The house's alert sources are the alerts app's own (AHT-231): home-sync wrote them into
// ~\.at-alerts\sources.json from the home profile's alerts/sources.json and its machines,
// and knows no app now.

// HouseSources are the always-on monitors, each expected to report within its MaxAge.
var HouseSources = []SourceSpec{
	{ID: "homesvc/nas", Name: "Home services", MaxAge: 600},
	{ID: "openbao/nas", Name: "Secret store monitoring", MaxAge: 900},
	{ID: "lights/hubitat", Name: "Light monitoring", MaxAge: 5400},
	{ID: "pcloud-sync/nas", Name: "pCloud sync", MaxAge: 90000},
}

// pcSources are the jobs each home PC reports as <prefix>/<pc>, by the name they show
// under. They have no MaxAge: only a report's own ExpectBy holds them to a time.
var pcSources = map[string]string{"home-sync": "Home sync", "event-logs": "Event logs", "alerts": "Alerts"}

// HouseCatalog is the house's catalog: HouseSources, then each PC job source that has
// reported (seen, the state's sources), named "Home sync · nelsonpc", in ID order.
func HouseCatalog(seen map[string]Source) Catalog {
	c := Catalog{Sources: slices.Clone(HouseSources)}
	var ids []string
	for id := range seen {
		prefix, pc, ok := strings.Cut(id, "/")
		if _, job := pcSources[prefix]; ok && job && pc != "" && !strings.Contains(pc, "/") {
			ids = append(ids, id)
		}
	}
	slices.Sort(ids)
	for _, id := range ids {
		prefix, pc, _ := strings.Cut(id, "/")
		c.Sources = append(c.Sources, SourceSpec{ID: id, Name: pcSources[prefix] + " · " + pc})
	}
	return c
}
