# KI-Arbeitsbereich in Bambu Studio

Mit **KI** rechts neben der 3D-Ansicht lässt sich das Panel ein- und ausblenden. Studio merkt sich die Sichtbarkeit. Für die lokalen Regeln ist kein KI-Dienst erforderlich.

1. Ein bearbeitbares FFF-Projekt öffnen und eine entsperrte Platte auswählen.
2. Ziel wählen und **Analysieren** anklicken. Die Analyse verwendet die aktive Platte. Die vorgeschlagenen Prozesswerte gelten projektweit. Lokale Überschreibungen bleiben bestehen.
3. Vorher, Nachher und die Begründungen prüfen. Ein Zielwechsel allein ändert keine Einstellungen.
4. **In Arbeitskopie übernehmen** sichert den bisherigen Stand unter `mcp_backups/projects`. Das geänderte 3MF liegt unter `mcp_workspace` im Datenverzeichnis und wird zum aktiven Speicherziel. Die letzten 30 Sicherungen werden aufbewahrt. Arbeitskopien selbst verwalten.
5. **Änderungen rückgängig** setzt die letzte Transaktion bei unverändertem Projekt zurück. Danach speichern, wenn die Rücknahme auch für die Datei gelten soll. Eine neue Analyse ersetzt die Vorschau und den Rückgängig-Verweis.
6. Alternativ zu Schritt 4 startet **A/B slicen · Arbeitskopie aktivieren** den echten Vergleich. A nutzt einen gültigen Slice oder berechnet ihn neu. B aktiviert den Vorschlag als eigene Arbeitskopie und slict erneut. Die Arbeitskopie bleibt aktiv, auch wenn B beim Slicen scheitert. Über Rückgängig lassen sich die Prozesswerte zurücksetzen. Angezeigt werden die Slicer-Schätzungen für Druckzeit, Gewicht und Werkzeugwechsel. Der Vergleich prüft weder Festigkeit noch Maßhaltigkeit und startet keinen Druck.
7. Zum Wiederaufnehmen nach dem Neustart die im Panel angezeigte 3MF-Datei und Platte öffnen. **Letzten Auftrag laden** stellt den letzten Stand mit Ziel, Vorschlägen, Ergebnissen und Verlauf wieder her. Eine unterbrochene Analyse per **Fortsetzen** weiterführen. Ein unterbrochener Vergleich wiederholt den offenen Durchlauf. Änderungen an der Wiederaufnahmedatei können das Laden verhindern. Projektkopien unter mcp_workspace enthalten Modelldaten und bleiben lokal gespeichert.

| Ziel | Regeln |
|---|---|
| Maximale Stabilität | Wandlinien und Fülldichte bei Bedarf erhöhen. Hohlkörper bleiben hohl. |
| Maximale Oberflächenqualität | Feinere Schichten und zusätzliche Decklagen anbieten. |
| Minimale Druckzeit | Gröbere Schichten je nach Überhanganteil und Düsendurchmesser vorschlagen. Fülldichte gegebenenfalls reduzieren. |
| Minimaler Materialverbrauch | Infill reduzieren. Vollmaterial und leere Füllung ausnehmen. |
| Maximale Maßhaltigkeit | Präzise Außenwand und feinere Schichten vorschlagen. |
| Automatische Optimierung | Bettkontakt und steile Flächen mit Schichthöhe, Wandlinien und Decklagen abgleichen. |

Die Regeln garantieren weder Optima noch mechanische Eigenschaften. Die Analyse addiert rohe Dreiecksflächen der druckbaren Modellteile. Kontakt bedeutet maximal 0,05 mm Abstand aller drei Eckpunkte vom Bett. Steile Flächen haben Normalen bis 45° zur Richtung nach unten, ausgenommen Kontaktflächen. Überlappungen, Negativvolumen und generierte Stützen können das Ergebnis verändern.

## MCP-Ablauf

- `workspace_batch` bündelt bis zu zwölf Leseaufrufe, etwa `{"calls":[{"name":"app_get_state"},{"name":"plate_list"}]}`. Jede Abfrage durchläuft die native Validierung. Keine Verschachtelung, Warteaufrufe oder Schreiboperationen.
- `workspace_delta` liefert zunächst `full` und `revision`. Danach `{"base":"<revision>"}` senden. Den RFC-6902-Patch auf den zugehörigen Stand anwenden. Bei `full` ersetzen. Bis zu acht Stände mit maximal je 1 MiB werden gespeichert. Enthalten sind App- und Modellübersicht, fünf Prozesswerte und Arbeitsbereich.
- `workspace_control` startet mit `{"action":"start","goal":"auto"}`. Weitere Ziele sind `strength`, `surface`, `time`, `material` und `accuracy`. Die Antwort enthält `id` und `cursor`.
- `workspace_events` mit `{"after":0,"waitMs":15000}` ab dem letzten Cursor aufrufen. Den gelieferten Cursor übernehmen. Bis zu vier wartende Anfragen, maximal 20 Sekunden, 96 Ereignisse im Speicher. Bei `reset` den Status neu lesen. Ereignisse umfassen Analyse, Transaktionen, Slicing und abgeschlossene schreibende MCP-Aufrufe.
- `workspace_control` mit `{"action":"status"}` liefert die Vorschau. `{"action":"pause","id":"<id>"}` hält die Analyse an der nächsten Blockgrenze an. Mit `{"action":"resume"}` fortsetzen. Nach Neustart die in `restoreProject` angegebene Datei und die nullbasierte Platte `restorePlate` öffnen und `{"action":"restore"}` senden. Passende Geometrieblöcke werden aus `mcp_advisor` wiederverwendet. Keine Wiederaufnahme von Übertragungen oder Druckaufträgen.
- Optional ersetzt `{"action":"refine","id":"<id>","edits":[{"key":"wall_loops","value":4,"reason":"Mehr Wandlinien für die Greiferbacke"}]}` den gesamten Vorschlag. Bis zu fünf verschiedene Werte mit Begründung sind möglich. Die neue ID verhindert das Übernehmen einer alten Vorschau.
- Nach Freigabe `{"action":"apply","id":"<aktuelle ID>","confirm":"APPLY_SETTINGS"}` senden. Rücknahme mit `{"action":"undo","id":"<undoId>","confirm":"UNDO_SETTINGS"}`. Bei zwischenzeitlichen Änderungen neu analysieren.

## Prüfung nach dem nächsten freigegebenen Build

- Unter Windows Panel in Vorbereitung und Vorschau ein- und ausblenden und nach Neustart prüfen.
- Platte mit mehreren Instanzen und Düsen testen. Zwischen Vorschau und Übernahme ein Objekt verschieben und Ablehnung kontrollieren.
- Eine große Analyse pausieren, Studio schließen und das Projekt wieder öffnen. Wiederverwendete Blöcke kontrollieren.
- Prüfsumme der Quelldatei vor und nach Übernahme vergleichen. Arbeitskopie separat öffnen und Prozesswerte kontrollieren.
- Zwei MCP-Clients mit unterschiedlichen Cursorn prüfen. Veraltete IDs, unbekannte Optionen, Schreibversuche in Stapeln und fehlende Bestätigungen müssen abgelehnt werden.


## Slicing-Vergleich per MCP

Bei einer aktuellen Vorschau mit Änderungen über `workspace_control` einmal `{"action":"compare","id":"<id>","confirm":"COMPARE_COPY"}` senden. Über `workspace_events` auf `comparison.finished` oder `comparison.failed` warten. In `status` stehen `comparison.baseline`, `comparison.candidate`, `deltaSeconds` und `deltaGrams`. Negative Differenzen bedeuten Einsparungen gegenüber A. Während des Vergleichs das Projekt unverändert lassen. Keine zusätzliche Übernahme senden.
