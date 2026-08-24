<#
    Compila el Informe 1.
      .\compilar.ps1            -> genera informe1.pdf
      .\compilar.ps1 -Check     -> lista todo lo que falta completar (placeholder{...})
      .\compilar.ps1 -Diagrams  -> recompila el diagrama de bloques a nivel de sistema
                                    desde documentation/requisitos/figuras/block_diagram/
                                    antes de generar el informe
      .\compilar.ps1 -Clean     -> borra archivos auxiliares
    Requiere una distribución LaTeX (MiKTeX o TeX Live) con latexmk en el PATH.
#>
param([switch]$Check, [switch]$Diagrams, [switch]$Clean)

if ($Check) {
    Select-String -Path "informe1.tex" -Pattern "placeholder\{|figuraPendiente\{" |
        ForEach-Object { "PENDIENTE  $($_.Filename):$($_.LineNumber)  $($_.Line.Trim())" }
    exit
}
if ($Clean) { latexmk -C; exit }

if ($Diagrams) {
    $diagDir = "..\..\..\documentation\requisitos\figuras\block_diagram"
    Push-Location $diagDir
    pdflatex -interaction=nonstopmode -halt-on-error block_diagram.tex
    latexmk -c block_diagram.tex
    Pop-Location
}

latexmk -pdf -interaction=nonstopmode -halt-on-error informe1.tex
