# Remaster Offline de Texturas no Google Colab (KTX2 + ASTC)

Pipeline pronto para transformar as texturas originais do Gran Turismo 4 em um pacote remasterizado com IA (**4x-UltraSharp** / Real-ESRGAN) e compressao nativa de GPU (**KTX2 v2 com ASTC 4x4 e 6x6 + mipmaps pre-gerados**) para o Meta Quest 3.

Com ASTC nativo, o Quest 3 carrega as texturas direto na GPU sem decodificar PNG nem gerar mipmaps na CPU, reduzindo o consumo de VRAM entre **4x (ASTC 4x4)** e **9x (ASTC 6x6)** em comparacao com RGBA8.

## Fluxo em 3 passos

### 1. Extrair as texturas do disco do GT4 no PC

Use o `gt4tool` do proprio repositorio para extrair todas as texturas (ou apenas um subconjunto por prefixo, como `car/hq/` ou `crs/`):

```bash
# Extrai o jogo inteiro
gt4tool textures gt4.iso ./textures_dump

# Ou apenas carros de alta qualidade e pistas especificas
gt4tool textures gt4.iso ./textures_dump car/hq/
gt4tool textures gt4.iso ./textures_dump crs/tsukuba
```

Compacte a pasta `textures_dump` em `.zip` (ou suba direto) para o Google Drive em `MyDrive/gt4-remaster/textures_dump`.

### 2. Rodar o remaster em GPU no Google Colab Pro+

1. Abra [`tools/remaster_colab/colab_remaster_gt4.ipynb`](../tools/remaster_colab/colab_remaster_gt4.ipynb) no Google Colab.
2. Em **Runtime > Change runtime type**, selecione GPU **L4**, **A100** ou **H100**.
3. Execute as celulas em ordem:
   - Instala `spandrel` (carregador PyTorch leve para `4x-UltraSharp.pth` e `RealESRGAN_x4plus.pth`, sem os problemas de compatibilidade do `basicsr`) e baixa o binario oficial do **ARM `astcenc` 5.2.0** para Linux.
   - Monta o Google Drive, aplica separacao RGB + Alpha com inpaint de borda, pula `*-anim-*.png`, roda upscaling 4x em FP16 com tiling e comprime cada textura com cadeia completa de mipmaps em `.ktx2`.
   - Salva progresso incremental (`RESUME = True`): se o Colab desconectar no meio de um lote grande, basta rodar de novo que ele retoma de onde parou.
   - Gera o `.zip` final pronto para o Quest 3.
4. Ao confirmar que o `.zip` esta salvo no Drive, encerre o runtime (`runtime.unassign()`) para nao gastar unidades de computacao à toa.

### 3. Instalar no Meta Quest 3

Voce tem duas opcoes:

- **Pelo menu do app:** transfira o `.zip` para o Quest 3 e abra **Settings > Mods > Install a mod**.
- **Via ADB (pasta descompactada):**

```bash
adb push work_mod_astc /sdcard/Android/data/org.gt4revisited.gt4r/files/mods/gt4_remaster_astc
```

## Regras tecnicas do pipeline

- **Filtro `*-anim-*.png`:** o `gt4tool textures` marca com `-anim-` todas as texturas que usam animacao de paleta CLUT no jogo (luzes de largada, placas luminosas, sinalizacao de pista). Substituir essas texturas congela a animacao; o packer pula esses arquivos automaticamente.
- **Alpha sem halo preto:** modelos de super-resolucao operam em RGB. Antes de enviar uma textura com transparencia para a IA, `inpaint_alpha_border` propaga a cor dos pixels opacos adjacentes para dentro da area transparente. Depois do upscaling, o canal alpha e redimensionado separadamente e recombinado. O downscale e a geracao de mipmaps usam alpha pre-multiplicado.
- **Perfis ASTC e teto de resolucao:**
  - **UI, HUD, menus, fontes, carros, rodas e pilotos:** `ASTC 4x4` (`vkFormat = 157`), teto padrao `2048px` (preservando proporcao).
  - **Pistas, asfalto, ceu, cenarios e pit:** `ASTC 6x6` (`vkFormat = 165`), teto padrao `1024px`.
- **Fallback para desktop:** se quiser usar o mesmo pack tanto no Quest 3 quanto no PC (onde GPUs desktop nao suportam ASTC), ative `--keep-png-fallback` (ou `KEEP_PNG_FALLBACK = True` no notebook). O engine prefere `.ktx2` em GPUs com ASTC e cai automaticamente para `.png` onde ASTC nao existe.

## Contrato binario KTX2 v2

O escritor (`tools/remaster_colab/ktx2_writer.py`) segue 1:1 o parser nativo em `engine/gt3r/src/formats/ktx2.{h,cpp}`:

- **Magic (12 bytes):** `\xABKTX 20\xBB\r\n\x1A\n`
- **Formatos aceitos (`vkFormat`):**
  - `157` (`VK_FORMAT_ASTC_4x4_UNORM_BLOCK`, padrao UI/HUD/carros)
  - `165` (`VK_FORMAT_ASTC_6x6_UNORM_BLOCK`, padrao pistas/ceu)
  - `158` (`ASTC_4x4_SRGB_BLOCK`) e `166` (`ASTC_6x6_SRGB_BLOCK`) opcionais via `--srgb`
- **Header:** `typeSize = 1`, `1 <= pixelWidth, pixelHeight <= 4096`, `pixelDepth = 0`, `layerCount = 0`, `faceCount = 1`, `supercompressionScheme = 0` (sem Zstd).
- **Mipmaps:** cadeia completa ate `1x1`, armazenada do menor para o maior nivel com alinhamento de 16 bytes, `byteLength == uncompressedByteLength == ceil(mw/bw) * ceil(mh/bh) * 16`.
- **Nomes no pack:** mesma convencao de chave hexadecimal de 16 digitos do PNG (`<prefixo>-<16hex>.ktx2` ou `<16hex>.ktx2`).

## Uso local via CLI e testes

Para empacotar localmente uma pasta de texturas ja ampliadas (requer `astcenc` no `PATH`):

```bash
python tools/remaster_colab/pack_remaster.py ./textures_upscaled ./mod_out \
  --zip ./gt4_quest3_remaster.zip \
  --max-side-4x4 2048 \
  --max-side-6x6 1024 \
  --quality medium \
  --workers 8
```

Para rodar a suite de testes unitarios (nao precisa de GPU nem de `astcenc` instalado):

```bash
python -m unittest -v tools/remaster_colab/test_remaster.py
```
