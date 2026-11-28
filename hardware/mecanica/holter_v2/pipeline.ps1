<#
Pipeline de la caja y los renders del Holter V2.

  .\pipeline.ps1 -Etapa todo                      # regenera todo desde los 3MF y los .kicad_pcb
  .\pipeline.ps1 -Etapa caja                      # perfil + caja (FreeCAD) + chequeo de interferencias
  .\pipeline.ps1 -Etapa render -Tomas interior_hero,final_persona -Ancho 3840 -Alto 2160 -Muestras 400 -Salida renders\finales
  .\pipeline.ps1 -Etapa video -Ancho 1920 -Alto 1080 -Muestras 128 -Salida renders\finales

Etapas: modelo -> texturas -> caja -> escena -> render -> video   ("todo" corre hasta render)
Tomas : interior_hero, interior_lado, interior_explotado, interior_macro,
        caja_abierta, caja_frente, caja_conector, caja_atras, caja_cenital, caja_perfil, caja_silla,
        final_estudio, final_persona
Video : video_electronica (una vuelta a la electronica) + video_caja (la tapa cierra y una vuelta a la caja)
#>
param(
    [ValidateSet("todo", "modelo", "texturas", "caja", "escena", "render", "video")]
    [string]$Etapa = "render",
    [string[]]$Tomas = @("interior_hero", "interior_lado", "interior_explotado", "interior_macro",
        "caja_abierta", "caja_frente", "caja_conector", "caja_atras", "caja_cenital", "caja_perfil", "caja_silla",
        "final_estudio", "final_persona"),
    [int]$Ancho = 854,
    [int]$Alto = 480,
    [int]$Muestras = 96,
    [string]$Salida = "renders\previews",
    [int]$Fps = 24,
    [int]$CuadrosElectronica = 144,
    [int]$CuadrosCaja = 192,
    [string[]]$Clips = @("video_electronica", "video_caja"),      # cuales renderizar; el video unido usa siempre los dos
    [switch]$GuardarBlend
)
$ErrorActionPreference = "Continue"
$root = $PSScriptRoot
$repo = (Resolve-Path "$root\..\..\..").Path
$scripts = "$root\scripts"
$work = "$root\work"
$caja = "$root\caja"
$kicad = "$repo\hardware\kicad"
# Referencia: primer export de Fusion (placas alineadas a los ejes; ahi estan medidas todas las cotas).
# Layout: el export vigente; se describe como un movimiento rigido de cada cuerpo respecto de la referencia.
$f3mfRef = "$kicad\holter v2\Holter V2.3mf"
$f3mfLayout = "$kicad\holter v2\Holter V2_2.3mf"
$model = "$work\3mf\3D\3dmodel.model"
$modelLayout = "$work\3mf_2\3D\3dmodel.model"
$layout = "$work\layout.json"

$blender = (Get-ChildItem "C:\Program Files\Blender Foundation\*\blender.exe" | Sort-Object FullName | Select-Object -Last 1).FullName
$freecad = (Get-ChildItem "C:\Program Files\FreeCAD*\bin\freecadcmd.exe" | Sort-Object FullName | Select-Object -Last 1).FullName
$kicadcli = (Get-ChildItem "C:\Program Files\KiCad\*\bin\kicad-cli.exe" | Sort-Object FullName | Select-Object -Last 1).FullName

function Expand-3mf($src, $dst) {
    New-Item -ItemType Directory -Force $dst | Out-Null
    Copy-Item $src "$dst\holter.zip" -Force
    Expand-Archive -Path "$dst\holter.zip" -DestinationPath $dst -Force
}

function Step-Modelo {
    Expand-3mf $f3mfRef "$work\3mf"
    Expand-3mf $f3mfLayout "$work\3mf_2"
    python -I "$scripts\match_layout.py" $model $modelLayout $layout
    python -I "$scripts\seccion.py" $model $layout "$work\seccion.png" --choques | Select-String -Pattern "CHOQUE|choques entre grupos"
}

function Step-Texturas {
    python "$scripts\pcb_textures.py" $kicadcli $work "principal=$kicad\holter v2\holter v2.kicad_pcb" "interfaz=$kicad\interfaz\interfaz.kicad_pcb" "bateria=$kicad\pack_baterias\pack_baterias.kicad_pcb"
    python -I "$scripts\pcb_align.py" $model "$work\tex"
    python "$scripts\gen_oled.py" "$work\tex\oled.png"
}

function Step-Caja {
    New-Item -ItemType Directory -Force $caja | Out-Null
    python -I "$scripts\perfil_caja.py" $model $layout $work
    $env:CAJA_OUT = $caja; $env:CAJA_WORK = $work; $env:CAJA_SCRIPTS = $scripts
    & $freecad "$scripts\caja_curva.py" *> "$work\caja_freecad.log"
    Get-Content "$work\caja_freecad.log" | Where-Object { "$_" -match "solidos=|SUELTO|interferencia|TRAZA|AVISO|Runtime|Assert" } | Select-Object -Unique
    python -I "$scripts\check_caja.py" $model $layout $caja
    python -I "$scripts\orientar_impresion.py" $caja $layout
}

function Step-Escena {
    & $blender -b --factory-startup --python "$scripts\build_scene.py" -- $model "$work\tex" $caja "$work\holter_scene.blend" $layout |
        Select-String -Pattern "scene saved|Error|Traceback" | ForEach-Object { $_.Line }
}

function Step-Render {
    $out = Join-Path $root $Salida
    New-Item -ItemType Directory -Force "$out\raw" | Out-Null
    foreach ($t in $Tomas) {
        $t0 = Get-Date
        $extra = @()
        if ($GuardarBlend) { $extra = @("--save", "$out\$t.blend") }
        & $blender -b "$work\holter_scene.blend" --python "$scripts\render_shots.py" -- $t "$out\raw\$t.png" $Ancho $Alto $Muestras --body "$work\bodies.blend" @extra |
            Select-String -Pattern "RENDER OK|Error|Traceback|persona:|GPU no" | ForEach-Object { $_.Line }
        python "$scripts\post.py" "$out\raw\$t.png" "$out\$t.png"
        "{0}: {1:n0} s" -f $t, ((Get-Date) - $t0).TotalSeconds
    }
}

function Step-Video {
    $out = Join-Path $root $Salida
    $frames = "$work\video_${Ancho}x${Alto}"
    # ojo: PowerShell no distingue mayusculas, esta lista no puede llamarse $clips (pisaria el parametro -Clips)
    $guion = @(@("video_electronica", $CuadrosElectronica), @("video_caja", $CuadrosCaja))
    $dirs = @()
    foreach ($c in $guion) {
        $name = $c[0]; $n = $c[1]; $t0 = Get-Date
        $dirs += "$frames\$name\post"
        if ($Clips -notcontains $name) { continue }
        New-Item -ItemType Directory -Force "$frames\$name\raw", "$frames\$name\post" | Out-Null
        & $blender -b "$work\holter_scene.blend" --python "$scripts\render_shots.py" -- $name "$frames\$name\raw" $Ancho $Alto $Muestras --anim $n |
            Select-String -Pattern "RENDER OK|Error|Traceback|GPU no" | ForEach-Object { $_.Line }
        python "$scripts\post.py" "$frames\$name\raw" "$frames\$name\post"
        & $blender -b --factory-startup --python "$scripts\encode_video.py" -- "$out\$name.mp4" $Fps "$frames\$name\post" |
            Select-String -Pattern "VIDEO OK|Error|Traceback" | ForEach-Object { $_.Line }
        "{0}: {1} cuadros en {2:n0} s" -f $name, $n, ((Get-Date) - $t0).TotalSeconds
    }
    & $blender -b --factory-startup --python "$scripts\encode_video.py" -- "$out\holter_v2.mp4" $Fps @dirs |
        Select-String -Pattern "VIDEO OK|Error|Traceback" | ForEach-Object { $_.Line }
}

switch ($Etapa) {
    "modelo" { Step-Modelo }
    "texturas" { Step-Texturas }
    "caja" { Step-Caja }
    "escena" { Step-Escena }
    "render" { Step-Render }
    "video" { Step-Video }
    "todo" { Step-Modelo; Step-Texturas; Step-Caja; Step-Escena; Step-Render }
}
