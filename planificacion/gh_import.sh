#!/usr/bin/env bash
# Importa planificacion_capstone.csv a GitHub Projects (v2).
# Requiere: gh CLI autenticado con scope 'project'  ->  gh auth refresh -s project,repo
#
# Paso 0: crear los campos personalizados EN LA UI del proyecto antes de correr esto:
#   Sprint (single select: S1..S7), Block (single select), Phase (single select),
#   Start date (date), End date (date).
#
# Uso: ./gh_import.sh <owner> <repo> <project-number>

OWNER=$1; REPO=$2; PROJNUM=$3
PROJID=$(gh project view "$PROJNUM" --owner "$OWNER" --format json -q .id)

tail -n +2 planificacion_capstone.csv | while IFS=, read -r line; do :; done  # placeholder

python3 - "$OWNER" "$REPO" "$PROJNUM" << 'PY'
import csv, subprocess, sys, json
owner, repo, projnum = sys.argv[1:4]
rows = list(csv.DictReader(open("planificacion_capstone.csv", encoding="utf-8-sig")))
for r in rows:
    body = f"{r['Body']}\n\n- Responsable: {r['Assignee']}\n- Bloque: {r['Block']}\n- Sprint: {r['Sprint']}\n- Fechas: {r['Start date']} → {r['End date']}"
    url = subprocess.check_output([
        "gh","issue","create","-R",f"{owner}/{repo}",
        "-t", r["Title"], "-b", body,
        "-l", r["Phase"]
    ], text=True).strip()
    subprocess.run(["gh","project","item-add",projnum,"--owner",owner,"--url",url], check=True)
    print("OK", r["Title"], url)
PY
# Los campos de fecha/sprint se setean después con:
#   gh project item-edit --id <ITEM_ID> --project-id <PROJ_ID> --field-id <FIELD_ID> --date 2026-08-24
# (obtén los ids con: gh project field-list <N> --owner <owner> --format json)
