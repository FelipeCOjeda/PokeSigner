# PokeSigner — ESP32-2432S028R (CYD)

Perfil de referência compatível com o SKU E32R28T (ESP32E 2.8 INCH, LCDWIKI) e para a placa amarela de 2,8″ com ESP32 clássico, LCD ILI9341 SPI (320 × 240 em paisagem), touch resistivo XPT2046, microSD e Bluetooth LE. O modelo e os controladores devem corresponder à placa física. O perfil usa as mesmas rotinas de criação, recuperação, verificação BIP39, passphrase personalizada, QR watch-only BIP84 e assinatura de PSBT das placas touch.

## Instalação e uso

1. No [instalador](https://felipecojeda.github.io/PokeSigner/), selecione **ESP32 touch 2,8″ - CYD**, modelo **ESP32-2432S028R / E32R28T**.
2. Na primeira inicialização, use a caneta ou toque firme no sinal de mais vermelho de cada um dos quatro cantos. A calibração é registrada na NVS. A 0.9.13 corrige a imagem espelhada do E32R28T e solicita nova calibração de toque após a atualização. Se os pontos não forem coerentes, a calibração repete os quatro alvos.
3. Defina um PIN de 6 dígitos antes de gravar a carteira. Depois crie ou restaure o backup na própria tela. O PIN digitado na inicialização seleciona qual carteira será aberta; até 4 carteiras podem ser configuradas, cada uma com seu próprio PIN distinto e uma identidade BIP84 diferente. Carteiras duplicadas são recusadas ao cadastrar. Use **Nova carteira** para adicionar e ativar uma carteira após a reinicialização, com o BLE desligado durante a configuração. Use **Trocar carteira** para escolher outra pelo PIN.
4. Para BLE, use o Signy 0.1.1 ou posterior. Leia o código da última página de revisão e digite-o no Signy para aprovar.
5. Para uso offline, desligue o BLE pelo menu antes de importar `unsigned.psbt` ou `unsigned.txt` no microSD. Revise e mantenha OK pressionado por dois segundos. Obtenha `signed.psbt` no cartão ou leia o QR.

O limite de PSBT de entrada é 16 KiB, para acomodar a RAM do ESP32 sem PSRAM.
O firmware já assinou mais de 15 transações reais com sucesso em placa CYD;
mantenha a revisão na tela antes de aprovar.

## Pinagem

| Periférico | GPIO |
|---|---|
| LCD ILI9341 | SCLK 14, MOSI 13, CS 15, DC 2, BL 21 |
| Touch XPT2046 | CLK 25, MOSI 32, MISO 39, CS 33, IRQ 36 |
| microSD | SCLK 18, MOSI 23, MISO 19, CS 5 |

O LCD ocupa SPI2 e o microSD ocupa SPI3. O touch usa SPI por GPIO próprio, sem disputar os dois barramentos. Os pinos ficam em `main/board_config.h`. Referência da placa: [pinout CYD](https://github.com/edemko/esp32-2432s028r-idf-clock).

## Compilar com ESP-IDF 5.4

```sh
idf.py -B build-cyd -D SDKCONFIG=sdkconfig.cyd -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.cyd.defaults" set-target esp32
idf.py -B build-cyd -D SDKCONFIG=sdkconfig.cyd -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.cyd.defaults" build
```

Confira `CONFIG_PS_BOARD_CYD_28=y` no sdkconfig gerado antes de gravar.
