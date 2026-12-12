param(
    [string]$ZipPath = "",
    [string]$ReleaseUrl = "https://github.com/codeboxqc/libinfer/releases/latest/download/libinfer-windows-x64.zip"
)

$ErrorActionPreference = "Stop"

$RootDir   = Split-Path -Parent $MyInvocation.MyCommand.Path
$ProjDir   = Join-Path $RootDir "Home Translator"
$StageDir  = Join-Path $RootDir "x64\Home Translator"
$TempDir   = Join-Path ([System.IO.Path]::GetTempPath()) ("libinfer_update_" + [guid]::NewGuid().ToString("N"))

try {
    New-Item -ItemType Directory -Force -Path $TempDir | Out-Null

    if ([string]::IsNullOrWhiteSpace($ZipPath)) {
        $ZipPath = Join-Path $TempDir "libinfer-windows-x64.zip"
        Write-Host "Downloading latest libinfer release from $ReleaseUrl ..."
        Invoke-WebRequest -Uri $ReleaseUrl -OutFile $ZipPath -UseBasicParsing
    } elseif (!(Test-Path $ZipPath)) {
        throw "Zip file not found: $ZipPath"
    }

    $ExtractDir = Join-Path $TempDir "extracted"
    Write-Host "Extracting $ZipPath ..."
    Expand-Archive -Path $ZipPath -DestinationPath $ExtractDir -Force

    New-Item -ItemType Directory -Force -Path $StageDir, (Join-Path $StageDir "cuda"), (Join-Path $StageDir "vulkan") | Out-Null

    $allFiles = Get-ChildItem -Path $ExtractDir -Recurse -File
    $copied = 0

    foreach ($f in $allFiles) {
        $name = $f.Name
        if ($name -eq "infer.h" -or $name -eq "infer.lib") {
            Copy-Item $f.FullName (Join-Path $StageDir $name) -Force
            Copy-Item $f.FullName (Join-Path $ProjDir $name) -Force
            Write-Host "  [header/lib] $name"
            $copied++
        }
        elseif ($name -match "^(ggml-cuda.*\.dll|cudart64_.*\.dll|cublas64_.*\.dll|cublasLt64_.*\.dll)$") {
            Copy-Item $f.FullName (Join-Path $StageDir "cuda\$name") -Force
            Write-Host "  [cuda]       cuda\$name"
            $copied++
        }
        elseif ($name -match "^ggml-vulkan.*\.dll$") {
            Copy-Item $f.FullName (Join-Path $StageDir "vulkan\$name") -Force
            Write-Host "  [vulkan]     vulkan\$name"
            $copied++
        }
        elseif ($name -match "^(infer\.dll|llama\.dll|ggml\.dll|ggml-base\.dll|ggml-cpu.*\.dll)$") {
            Copy-Item $f.FullName (Join-Path $StageDir $name) -Force
            Write-Host "  [core dll]   $name"
            $copied++
        }
    }

    if ($copied -eq 0) {
        throw "No libinfer files (infer.dll, infer.lib, llama.dll, ggml*.dll) were found in the zip archive."
    }

    # Immediately sync into existing Release / Debug output folders as well
    foreach ($cfg in @("Release", "Debug")) {
        $outDir = Join-Path $RootDir "x64\$cfg"
        if (Test-Path $outDir) {
            foreach ($pat in @("infer.dll", "llama.dll", "ggml.dll", "ggml-base.dll", "ggml-cpu*.dll")) {
                Get-ChildItem -Path $StageDir -Filter $pat -ErrorAction SilentlyContinue | ForEach-Object {
                    Copy-Item $_.FullName (Join-Path $outDir $_.Name) -Force
                }
            }
            foreach ($sub in @("cuda", "vulkan")) {
                $srcSub = Join-Path $StageDir $sub
                $dstSub = Join-Path $outDir $sub
                $dlls = Get-ChildItem -Path $srcSub -Filter "*.dll" -ErrorAction SilentlyContinue
                if ($dlls) {
                    New-Item -ItemType Directory -Force -Path $dstSub | Out-Null
                    foreach ($d in $dlls) {
                        Copy-Item $d.FullName (Join-Path $dstSub $d.Name) -Force
                    }
                }
            }
            Write-Host "Synced DLLs -> $outDir"
        }
    }

    Write-Host "`nDone! Updated $copied files. Future Visual Studio builds will auto-sync all DLLs and infer.lib."
}
finally {
    if (Test-Path $TempDir) {
        Remove-Item $TempDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
