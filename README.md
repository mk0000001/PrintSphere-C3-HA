![PrintSphere C3 HA](docs/header.png)

Home Assistant에서 최대 10대의 3D 프린터를 설정하고 ESP32-C3 원형 화면에서 출력 상태와 카메라를 확인합니다.

A community ESPHome port of [PrintSphere](https://github.com/cptkirki/PrintSphere) with a Home Assistant configuration panel, direct Bambu LAN telemetry and Moonraker support. Modified for ESP32-C3. Non-commercial use only under the [upstream license](LICENSE).

[![HACS에서 저장소 등록](https://my.home-assistant.io/badges/hacs_repository.svg)](https://my.home-assistant.io/redirect/hacs_repository/?owner=mk0000001&repository=PrintSphere-C3-HA&category=integration)
[![HA 통합 추가](https://my.home-assistant.io/badges/config_flow_start.svg)](https://my.home-assistant.io/redirect/config_flow_start/?domain=printsphere_bridge)

| 기본 스탯 | 커버 | 카메라 |
|:---:|:---:|:---:|
| ![Stats](docs/0.png) | ![Cover](docs/1.png) | ![Camera](docs/2.png) |

렌더링 예시입니다. 카메라의 숫자와 출력물은 예시 데이터입니다.

## 설치

1. **Home Assistant**에서 위 HACS 버튼으로 이 저장소를 사용자 지정 저장소로 등록하고 PrintSphere C3 HA를 다운로드합니다. 수동으로 설치하려면 [printsphere_bridge](custom_components/printsphere_bridge) 폴더를 그대로 `/config/custom_components/`에 복사합니다. HA Core를 재시작합니다.
2. **ESPHome Device Builder**에는 [esphome](esphome) 폴더 안의 `printsphere-c3.yaml`과 `printsphere/`를 함께 복사합니다. HACS는 HA 통합만 설치합니다. 기존 설정과 키를 먼저 백업하세요.
3. 공통 `/config/esphome/secrets.yaml`에 `wifi_ssid`, `wifi_password`를 준비합니다. [키 예시](esphome/printsphere/secrets.example.yaml)를 `/config/esphome/printsphere/secrets.yaml`로 복사해 기기별 API 암호화 키와 OTA 비밀번호를 설정합니다. 새 API 키는 `openssl rand -base64 32`로 만들 수 있습니다. 기존 기기는 기존 키를 유지합니다.
4. 아래 핀 배치를 확인하고 최초 펌웨어는 USB로 설치합니다. HA의 ESPHome 통합에 디스플레이를 연결합니다. 기존 ESPHome 기기가 있다면 동일한 장치 이름을 중복 사용하지 마세요.
5. 위 **HA 통합 추가** 버튼 또는 설정 → 기기 및 서비스 → 통합 추가 → PrintSphere Bridge에서 C3를 선택합니다. C3에서 접속 가능한 HA 기준 URL을 입력합니다. 예시 주소 `https://homeassistant.invalid`는 동작하지 않습니다. 신뢰할 수 있는 HTTPS 주소를 권장합니다. 경로와 토큰은 입력하지 않습니다.
6. Bridge 구성에서 슬롯과 프린터를 선택합니다. 1~3번의 H2C·A1 이름과 센서 ID는 예시이므로 실기 설정으로 바꾸세요. 기기가 재연결되면 Printer Configuration과 HA Image Link를 확인합니다. HA 사이드바의 PrintSphere에서 프린터를 확인할 수 있습니다.

## HACS와 ESPHome 업데이트

이미 Bridge가 있으면 기존 통합을 유지하고 HACS에서 이 저장소를 설치한 뒤 HA Core를 재시작합니다. 통합을 다시 추가하면 안 됩니다.

로컬 ESPHome Device Builder에서 기본 프로젝트 구조를 쓰는 경우 다음 절차로 한 번만 연결합니다.

1. `/config/esphome` 프로젝트를 백업하고 빈 파일 `/config/esphome/printsphere/.github-sync`를 만듭니다.
2. Core를 재시작하고 `printsphere/github.yaml`이 생성되었는지 확인합니다. 기존 `device.yaml`에서 기본 센서 ID 세 개와 HA 주소를 가져옵니다. 별도 수정한 코드는 자동 병합되지 않습니다.
3. `printsphere-c3.yaml`에서 `!include printsphere/device.yaml`을 `!include printsphere/github.yaml`로 변경합니다. Wi-Fi와 API·OTA 키 파일은 그대로 둡니다.
4. 이후 **HACS 업데이트 → Core 재시작 → ESPHome Device Builder → PrintSphere C3 → Install → On the network** 순서로 설치합니다. HACS만 업데이트하면 기기는 기존 펌웨어로 계속 작동합니다. 생성 파일 첫머리에서 릴리스 버전을 확인하세요.

복구하려면 include를 원래대로 돌리고 동기화 표시 파일을 제거한 뒤 필요하면 기존 프로젝트를 다시 설치합니다. 생성된 `ps_*` 폴더는 로컬 설정을 포함할 수 있으므로 공개하지 마세요.

Maintainers should stage the public ESPHome sources, run `python tools/bundle.py`, then `git add -f custom_components/printsphere_bridge/firmware.zip` before tagging a release.

## 카메라와 커버

HA의 PrintSphere 패널에서 **카메라**와 **커버 이미지** 탭을 따로 선택합니다. 카메라 카드를 누르면 HA가 영상을 열고, 커버 카드는 출력물 미리보기를 표시합니다. Moonraker에서 카메라 형식으로 제공하는 썸네일도 커버로 분류합니다.

C3의 하단 화살표로 **COVER**와 **CAM**을 각각 선택합니다. 가운데를 탭하면 상태 화면으로 돌아갑니다. 좌우 스와이프는 같은 화면에서 프린터만 바꿉니다. HA 기기 화면의 **Cover Page**, **Camera Page** 버튼으로도 바로 열 수 있습니다. CAM은 45초간 터치가 없으면 상태 화면으로 돌아갑니다.

## 프린터별 설정

| 방식 | 준비 사항 |
|---|---|
| Bambu LAN | 프린터의 로컬 연결 허용, 주소, 일련번호, LAN 액세스 코드가 필요합니다. C3는 MQTT로 상태만 읽습니다. 클라우드 연결을 유지한 환경에서도 시험했습니다. |
| HA Bambu Lab | HA에 등록된 프린터 및 커버 엔티티를 선택합니다. A1 대기 중 저장본 복구는 별도 자동화가 /media/printer-alerts/starts/에 해당 프린터의 PNG를 저장한 경우에만 가능합니다. |
| Klipper / Moonraker | 먼저 HA에 Moonraker 기기를 등록하고 Bridge의 Klipper 빠른 등록에서 본체와 슬롯을 선택합니다. current_print_state와 progress 센서가 필요합니다. 기기별 제어 및 매크로는 HA에 노출된 항목에 따라 다릅니다. [선택 사항인 상태 표시 매크로](klipper/printsphere_status.cfg)를 검토한 뒤 사용하세요. |
| K2 Plus | Moonraker 연결에 프린터의 사설 IPv4 주소를 사용합니다. HA에서 프린터의 로컬 WebRTC 서비스에 접근할 수 있어야 합니다. |

## 영상과 진단

- H2C와 K2 Plus는 HA 관리형 go2rtc와 FFmpeg를 이용해 로컬 스트림을 연속 디코딩합니다. 별도의 PC 브라우저가 필요 없습니다. HA 내부 API 또는 실행 환경이 호환되지 않으면 스냅샷 방식으로 돌아갑니다. 카메라의 `display_transport` 속성에서 확인하세요.
- A1은 같은 프린터의 HA 로컬 JPEG를 재사용하거나 LAN JPEG 리더를 사용합니다. 카메라 갱신 속도는 프린터와 네트워크에 따라 달라집니다.
- C3는 152×96 RGB565 프레임을 요청합니다. 메모리가 부족하면 해상도가 낮아질 수 있습니다. 카메라에서 45초간 조작하지 않으면 스탯으로 복귀합니다.
- 1번 슬롯은 H2C용입니다. 특정 비차단 HMS 조합 0500_0600_0002_0005 및 0006만 존재하고 출력 오류가 꺼져 있으면 정상 출력·준비·완료·대기 중 NOTICE로 표시합니다. 원본 진단은 유지합니다. 다른 모델로 변경할 경우 [분류 조건](esphome/printsphere/printsphere_sources.h)을 검토하세요.
- HA 구성과 백업에는 장치 인증 정보가 포함될 수 있습니다. 저장소나 이슈에 실제 설정 파일, 액세스 코드, 토큰을 공유하지 마세요.

## 하드웨어와 검증

ESP32-C3, GC9A01A 240×240, CST816 터치 기준입니다. 다른 보드에서는 [device.yaml](esphome/printsphere/device.yaml)을 먼저 검토하세요.

| 용도 | GPIO |
|---|---|
| LCD CLK / MOSI / CS / DC | 6 / 7 / 10 / 2 |
| 백라이트 | 3 |
| 터치 SDA / SCL / INT / RESET | 4 / 5 / 0 / 1 |

공개본은 실기 버전 4.13.0에서 개인 프린터 ID, HA 주소와 기기 키를 제외한 배포본입니다. 설정 예시는 실기 인증 정보로 교체해야 합니다. HA 통합 테스트는 각 파일을 별도 프로세스로 실행합니다.

```sh
python -m pip install aiohttp pillow voluptuous
for t in tests/test_*.py; do python "$t" || exit 1; done
```

## Attribution and changes

Modified from PrintSphere by Cpt_Kirk. Changes include the C3 strip renderer, mirrored camera edges, cooperative scheduling, HA configuration and camera bridge, Klipper mapping and direct LAN telemetry. Independent community project. See [FNCL 1.1](LICENSE) for non-commercial sharing conditions. The [certificate notices](esphome/printsphere/components/printsphere_bambu/UPSTREAM.md), [ha-bambulab MIT notice](esphome/printsphere/components/printsphere_bambu/LICENSE.ha-bambulab) and [font licenses](esphome/printsphere/fonts) apply to their respective material.
