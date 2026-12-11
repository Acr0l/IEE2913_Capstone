<#
    Compila el informe final sin depender de latexmk (no requiere Perl).
      .\compilar.ps1          -> build\InformeFinal.pdf
      .\compilar.ps1 -Check   -> lista lo que falta (placeholders y figuras)
      .\compilar.ps1 -Clean   -> borra la carpeta build
    Requiere MiKTeX o TeX Live con pdflatex y bibtex en el PATH.
    MiKTeX instala solo los paquetes que falten (IEEEtran, babel-spanish, siunitx...).
#>
param([switch]$Check, [switch]$Clean)
Set-Location $PSScriptRoot
$doc = "InformeFinal"

if ($Check) {
    Select-String -Path "sections\*.tex", "$doc.tex" -Pattern "placeholder\{" |
        ForEach-Object { "PENDIENTE  $($_.Filename):$($_.LineNumber)" }
    Select-String -Path "sections\*.tex" -Pattern "\\figura\{(fig/[^}]+)\}" -AllMatches |
        ForEach-Object { $_.Matches } | ForEach-Object { $_.Groups[1].Value } |
        Where-Object { -not (Test-Path $_) } | ForEach-Object { "FIGURA FALTANTE  $_" }
    exit
}
if ($Clean) { if (Test-Path build) { Remove-Item -Recurse -Force build }; exit }

New-Item -ItemType Directory -Force build | Out-Null
$tex = @("-interaction=nonstopmode", "-file-line-error", "-synctex=1", "-output-directory=build", "$doc.tex")
pdflatex @tex | Out-Null
bibtex "build/$doc"
pdflatex @tex | Out-Null
pdflatex @tex | Select-String -Pattern "^.*:\d+:|Output written|undefined" 
Write-Host "PDF: build\$doc.pdf"
