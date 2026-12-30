# PokeSigner para ESP32-S3 touch de 3,5″

Protótipo baseado no PokeSigner v0.9.0, revisão `82d2608`. Este pacote contém o código-fonte e um perfil de referência para 320 × 480 ou 480 × 320. Confira o esquema da sua placa antes de gravar. O perfil usa touch, Bluetooth LE e QR na tela, sem câmera e sem iniciar Wi-Fi.

## Guition JC3248W535C_I_Y

No instalador, selecione **JC3248W535C_I_Y**. Esse perfil usa o AXS15231B em QSPI e o touch capacitivo em I²C 0x3B, orientação 480 × 320 e flash de 16 MB. A rotação usa a PSRAM Octal de 8 MB da placa. O leitor integrado usa SDMMC de um bit. A seção seguinte descreve a opção genérica ST7796S + FT6x36.

Para compilar o perfil Guition em uma pasta separada:

```sh
idf.py -B build-jc -D SDKCONFIG=sdkconfig.jc -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.jc3248w535c.defaults" set-target esp32s3
idf.py -B build-jc build
```

[Especificação do fabricante](https://www.guition.com/icms/upload/fb081940d6fc11f09850077a33e1404f/FTPData/UEditor/file/2026121/1768961095054/JC3248W535%20Specifications-EN.pdf)

## Placa e controladores

Edite `main/board_config.h`. Os GPIO abaixo são um **exemplo de ligação para módulos separados**, sujeito ao esquema e à pinagem da placa.

| Dispositivo | Interface | GPIO do exemplo |
| --- | --- | --- |
| LCD ST7796S RGB565 | SPI2, 4 fios | MOSI 11, CLK 12, CS 10, DC 9, RST 8, BL 7 |
| Touch FT6x36 | I²C 0, endereço 0x38 | SDA 4, SCL 5 |
| microSD | SPI3 | MOSI 16, MISO 17, CLK 18, CS 15 |

- Defina `PS_S3_LANDSCAPE` como `1` para 480 × 320 ou `0` para 320 × 480. Ajuste `PS_S3_TOUCH_SWAP` e `PS_S3_TOUCH_FLIP_X/Y` para alinhar os toques aos quatro cantos. Antes do primeiro uso, confirme fisicamente a correspondência entre o botão visível e a área que responde ao toque.
- Confira tensão, GND comum, pull-ups I²C, polaridade do backlight e GPIO reservados pela flash/PSRAM ou conectados em sua placa. O touch precisa estar alimentado e fora de reset.
- A interface de desenho fica em `main/display.h`, o backend I²C em `main/touch.c` e o acesso de teste ao cartão em `main/psbt_sd.c`. Placas com RGB/8080/QSPI ou touch de outro controlador precisam de um backend correspondente. O perfil ST7796S usa a sequência DCS básica. Alguns módulos exigem inicialização adicional do fabricante.
- A flash padrão é de 4 MB. Configure a capacidade real por `idf.py menuconfig` se necessário. O protótipo não depende de PSRAM.

## Instalador por USB

Extraia o ZIP inteiro. No Windows, abra `installer/Instalar-Windows.bat`. No macOS, use `installer/Instalar-Mac.command`. No Linux, use `installer/Instalar-Linux.sh`. A página local funciona no Chrome ou Edge com Web Serial. Selecione **ESP32-S3 TOUCH** e confira a pinagem para liberar o botão de instalação. A imagem do instalador usa 480 × 320. Escolha o build manual abaixo para 320 × 480 ou outra pinagem.

A pasta `docs/` inclui a mesma opção para o instalador web. Grave somente o perfil compatível com a sua placa.

## Build e gravação

Use ESP-IDF **5.4.4**. Abra o terminal do ESP-IDF ou execute o script de exportação da instalação. Na raiz extraída do ZIP:

```sh
idf.py set-target esp32s3
idf.py build
idf.py -p PORT flash monitor
```

Substitua `PORT` por sua porta, por exemplo `COM5` ou `/dev/ttyACM0`. Ao abrir a tela inicial, use somente uma carteira de teste até conferir os controles e o fluxo completo na sua placa.

## Signy

Signy aparece no rodapé das telas touch, inclusive durante o backup, a revisão de transações e a exibição de QR. Na tela inicial e nos dados, ele pisca enquanto aguarda. Na Guition, também sorri quando você toca numa opção e comemora a assinatura concluída.

## Resgatar uma carteira

Na configuração inicial, toque em **Resgatar carteira**. O firmware aceita backups BIP39 de 12, 15, 18, 21 ou 24 palavras. Você pode digitar por letras ou pela posição de cada palavra na lista oficial. Cada teclado exibe todas as letras ou os dígitos na mesma tela, inclusive ao digitar a passphrase. Nas palavras do backup, **Voltar** retorna à palavra anterior ou sai do resgate se você estiver na primeira. Toque em < para apagar e em OK para confirmar a palavra mostrada. Use a passphrase original. Para backups antigos com Pokémon, escolha Personalizada e digite a passphrase completa no formato `pokemon:<dex sem zeros à esquerda>:<Nome>`, respeitando maiúsculas e minúsculas. O [mapeamento original](https://github.com/FelipeCOjeda/PokeSigner/blob/cd938b0/main/pokemon_gen1.h) permite recuperar o nome a partir do Dex. O resgate valida o checksum antes de gravar. Em uma placa já configurada, o firmware abre a carteira armazenada ao iniciar.

## Criar a carteira

1. Escolha **Dados** ou **Moeda**. Registre de 3 a 48 jogadas de d6 ou de 12 a 144 lançamentos de moeda. O firmware mistura o tipo, a contagem e os resultados com uma coleta independente do RNG do ESP32-S3 via SHA-256.
2. Anote as 24 palavras BIP39 em ordem. São doze palavras por tela. Use **Avançar** e responda às quatro posições sorteadas.
3. Escolha **Nenhuma** ou **Personalizada**. A opção personalizada aceita os caracteres ASCII oferecidos pelo teclado e pede a digitação completa novamente.
4. Defina um PIN de 6 dígitos e confirme. Ele será pedido a cada inicialização antes de derivar e expor a carteira.
5. O perfil S3 grava a carteira somente depois dessas etapas. O BLE é iniciado depois da geração, da verificação e da derivação. Toque em **OK** na tela inicial para abrir o menu. O menu permite desligar ou religar o BLE com reinício.

A seed fica em NVS, junto com a passphrase. O acesso à carteira derivada exige um PIN de 6 dígitos digitado na tela antes de qualquer derivação; o PIN digitado seleciona qual carteira será aberta. O dispositivo suporta até 4 carteiras, cada uma com seu próprio PIN distinto e uma identidade BIP84 diferente. Carteiras duplicadas são recusadas ao cadastrar. Use **Nova carteira** para adicionar e ativar uma carteira após a reinicialização, com o BLE desligado durante a configuração. Use **Trocar carteira** para escolher outra pelo PIN. O perfil de referência não provisiona criptografia de flash/NVS nem secure boot. Trate o firmware como protótipo e use uma seed descartável. O S3 tem um namespace separado dos perfis anteriores.

## Watch-only e PSBT

- **QR watch-only.** Na tela inicial, toque em **Avançar** para abrir **QR CODE - XPUB BIP 84** e exibir o descriptor Native SegWit da conta 0 em mainnet, com chave pública, fingerprint mestre e checksum. Escaneie pelo fluxo de importação da BlueWallet ou do Sparrow. Para manter o rádio desligado, toque em **OK → Desligar BLE → Reiniciar** antes de abrir o QR.
- **PSBT pelo BLE.** Pareie usando o código exibido na tela. Envie uma PSBT v0 pelo cliente do PokeSigner. Na BlueWallet, copie o texto em **View raw PSBT**. Cole a PSBT externa no Signy e escolha **Enviar ao PokeSigner**. Toque em **Avançar** para passar pelas páginas de rede, destinos, valores, taxa e troco. Na última página, digite no Signy o código de seis dígitos exibido na Guition. A placa exige que todas as páginas tenham sido revisadas. **Voltar** cancela. O firmware usa o assinador BIP84/BIP86 trazido do projeto e retorna a PSBT ao app. Também há QR UR `crypto-psbt` após a assinatura.
- **PSBT offline por microSD.** Com o BLE desligado, coloque `unsigned.psbt` binária ou salve o texto Base64 como `unsigned.txt` na raiz do cartão FAT32. Se os dois arquivos estiverem presentes, `unsigned.psbt` tem prioridade. Na placa toque em **OK → MicroSD** e revise a transação. Segure **OK** por dois segundos na última página e solte para assinar. A placa mostra o QR da PSBT assinada e tenta salvar `signed.psbt` no cartão. Se já houver um arquivo com esse nome, use o QR ou retire o arquivo anterior antes de assinar. Em uma configuração sem preferência BLE gravada, o rádio inicia ligado. Preferências já gravadas são respeitadas. Para mudar, selecione **Ligar BLE** ou **Desligar BLE** no menu e reinicie.

Tela, touch, pareamento com o Android e assinatura já foram exercitados em mais
de 15 transações reais com sucesso no ESP32-S3 físico.
Veja o README original para detalhes do protocolo e do núcleo de PSBT.

## Referências de hardware

- [ST7796S, datasheet do controlador](https://docs.espressif.com/projects/esp-dev-kits/en/latest/_static/esp32-s3-lcd-ev-board/datasheets/3.5_320x480/ST7796S_SPEC_V1.0.pdf)
- [ESP-IDF 5.4, driver I²C do ESP32-S3](https://docs.espressif.com/projects/esp-idf/en/v5.4/esp32s3/api-reference/peripherals/i2c.html)
