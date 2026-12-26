# renku-usbdac

For English, see [`README.md`](README.md).

[RenkuOS](https://github.com/RenkuOS/Source)(Haiku 기반)에서 USB DAC가
꽂혀 있을 때 **미디어 서버의 기본 오디오 출력**을 자동으로 USB DAC으로
전환하고, 뽑으면 내장 스피커로 자동 복귀시키는 유저스페이스 도구입니다.

## 왜 별도의 커널 드라이버가 아닌가

Haiku에는 이미 USB Audio Class(UAC) 재생을 담당하는 커널 드라이버
`usb_audio`가 있고, DAC을 꽂으면 `/dev/audio/hmulti/usb` 장치 파일과 함께
`multi_audio` add-on 을 거쳐 미디어 노드를 발행합니다. 그런데:

- media_server의 **기본 출력**은 USB DAC이 꽂혀도 자동 전환되지 않고,
- 부팅 시 믹서↔DAC 연결 포맷이 DAC 클럭과 어긋나 "지직거림"이
  발생하며,
- DAC을 뽑아도 내장 코덱으로 복귀하지 않습니다.

`renku-usbdac`은 그 세 가지를 보완하는 얇은 Media Kit(`BMediaRoster`)
사용 CLI입니다. 커널 모듈이 아니라 `g++`로 빌드합니다.

## 빌드 / 설치

```
./install.sh
```

다음이 설치됩니다:

| 경로 | 내용 |
|---|---|
| `~/config/non-packaged/bin/renku-usbdac` | CLI 바이너리 |
| `~/config/settings/launch/renku-usbdac` | 로그인 시 `watch`를 자동 시작하는 `launch_daemon` job |
| `~/config/var/log/renku-usbdac-watch.log` | watch 데몬 로그 |

`install.sh`가 끝날 때 watch 데몬도 현재 세션에서 바로 시작합니다.

## 사용법

```
renku-usbdac list              물리 오디오 출력 노드를 나열
renku-usbdac status            현재 기본 오디오 출력을 표시
renku-usbdac set-usb           USB DAC 로 기본 출력 전환 + 레이트 재협상
renku-usbdac set <id>          특정 노드 id 로 전환
renku-usbdac watch             폴링하며 DAC 가 (안)보일 때마다 자동 전환
renku-usbdac params [id]       노드의 BParameterWeb 전체를 덤프
renku-usbdac rates [id]        지원되는 샘플레이트 목록 (기본: USB DAC)
renku-usbdac rate <hz> [id]    DAC 샘플레이트를 설정
```

예시 — DAC가 이미 꽂혀 있는 상태:

```
$ renku-usbdac list
physical audio outputs (2):
  *    id=2     Intel SOF Speaker
    U  id=6     V6633?
$ renku-usbdac set-usb
default audio output switched to node id=6
DAC 출력 주파수: re-asserted to 384000 Hz (forces graph re-negotiation)
```

## 동작 원리

### 라우팅
1. `BMediaRoster::GetLiveNodes`로 `B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT`
   종류의 live 노드(=물리 사운드카드 출력)를 가져옵니다.
2. `/dev/audio/hmulti/` 아래에 `usb*` 이름의 장치 파일이 있으면 USB DAC
   이 꽂혀 있다고 판정합니다. multi_audio는 USB 제품 문자열("V6633"
   등)을 노드 이름에 그대로 쓰므로 노드 이름만으로는 일반 USB 감지가
   어렵습니다. 그래서 `/dev` 쪽 신호와 "노드 이름이 SOF/HDA 같은
   내장 코덱 프리픽스가 **아닌** 것" 이라는 조건을 함께 씁니다.
3. `BMediaRoster::SetAudioOutput(node)`로 믹서가 연결할 기본 출력을
   그 노드로 바꿉니다. 이후 새로 열리는 스트림은 USB DAC으로 흐릅니다.

이미 재생 중인 앱은 보통 재접속하지 않으면 전환을 알아채지 못하므로
플레이어를 다시 시작하거나 트랙을 다시 열어 주십시오.

### 핫플러그 / 핫언플러그
`watch` 서브커맨드가 2초 주기로 USB DAC 유무를 확인하여:

- DAC가 새로 보이면 → `SetAudioOutput(USB DAC)` + 레이트 재협상
- DAC가 사라지면 → 내장 코덱 노드를 찾아 `SetAudioOutput(내장)`
  + 레이트 재협상

로그인 시 `launch_daemon`이 이 `watch`를 자동 기동하므로 평소에는
사용자가 의식할 필요가 없습니다.

### 왜 "지직거림" 이 생겼다가 사라졌는가
Haiku `usb_audio`는 부팅 시 DAC를 (예컨대) 384 kHz 32-bit로
초기화하지만, 경우에 따라 media_server 측의 믹서↔DAC 연결 포맷이
그 클럭과 맞지 않게 설정됩니다. 그러면 커널 로그에

    _MultiSetGlobalFormat::Rate mismatch on shared clock 1 ...
                                                   not reconciled

가 찍히고, DAC은 자기 클럭 기준으로 샘플을 꺼내는데 그 샘플이 의도된
포맷이 아니라 심각하게 찌그러진 소리가 납니다.

`BParameter::SetValue()`로 DAC의 "출력 주파수" 파라미터를 다시
(같은 값이라도) 써 주면 media_server가 믹서↔DAC 연결을 재협상합니다.
이 재협상으로 미스매치가 해소되고 소리가 정상화됩니다. `set-usb`와
`watch`는 전환 직후 이 재협상을 자동으로 트리거합니다.

### 왜 믹서를 384 kHz로 "설정"할 수 없는가
Haiku의 시스템 오디오 믹서는 BParameterWeb에 **샘플레이트 선택
파라미터를 노출하지 않습니다**. 믹서의 출력 포맷은 자신이 연결된
물리 출력(여기서는 USB DAC) 포맷을 따라갑니다. 그러므로:

1. DAC을 384 kHz로 둔다(`usb_audio` 기본값)
2. `set-usb`가 믹서↔DAC 연결을 재협상
3. 믹서는 자동으로 "출력 쪽 = 384 kHz 32-bit"로 맞춤
4. 앱 → 믹서 입력(예: 48 kHz float)은 믹서 내부에서 384 kHz로
   리샘플되어 DAC으로 전송(알고리즘: "리샘플링 알고리즘" 파라미터,
   기본값 "고품질(선형 인터폴레이션)")

즉 사용자가 수동으로 믹서 레이트를 지정하지 않아도 DAC의 레이트가
곧 최종 출력 레이트가 됩니다. 믹서의 내부 믹싱 자체를 네이티브
384 kHz로 돌리고 싶다면 그것은 미디어 서버 코어 수정이며 본 도구의
범위 밖입니다.

## 한계

- 완전 비트-퍼펙트 경로는 Haiku 믹서가 아직 제공하지 않아 이 도구만
  으로는 불가합니다. 믹서 내부 리샘플링을 피하려면 Haiku `mixer`
  add-on 쪽 수정이 필요합니다.
- DSD(네이티브)·DoP 지원은 `usb_audio`가 아직 거부합니다
  (`formats 0x80000000 are not supported`). 이는 커널 드라이버 패치가
  필요하며 본 도구의 범위를 벗어납니다.
- Dell Chromebook 3110 에서 뽑았을 때 내장 스피커로 자연스럽게
  이어지려면 `renkuos-chromebook-3110-patch` 의
  [`0008-sof-release-the-DAI-on-every-pcm-stop`](https://github.com/rainygirl/renkuos-chromebook-3110-patch/blob/main/patches/0008-sof-release-the-DAI-on-every-pcm-stop-so-the-speaker.patch)
  패치가 적용되어 있어야 합니다. 그 패치가 없으면 `media_server` 가
  쓰는 stop 경로에서 SOF 드라이버가 `TRIGGER_STOP` 만 보내 SSP1 이
  이전 스트림에 묶인 채로 남고, 다음 `STREAM_TRIG_START` 가
  `-16 (EBUSY)` 후 영구적으로 `-22 (EINVAL)` 로 거부됩니다 —
  믹서가 한 번이라도 재연결되면 내장 스피커가 영원히 못 나옵니다.
  패치는 Linux 의 hw_params / hw_free 쌍을 커널 수준에서 미러링해
  해결합니다. 패치가 아직 설치되지 않은 상태에서 USB DAC 꽂았다 뺀
  뒤 내장 스피커가 나오지 않으면 재부팅이 임시 우회입니다.

## 구성

```
renku-usbdac/
├── README.md               영어 (주 문서)
├── README.ko.md            이 파일
├── Makefile                상위 빌드
├── install.sh              원클릭 빌드/설치/전환
├── launch/
│   └── renku-usbdac        launch_daemon job 설정
└── userspace/
    ├── renku_usbdac.cpp    Media Kit 호출부
    └── Makefile
```

## AI 사용 고지

이 도구의 일부는 AI 코딩 도구(Anthropic의 Claude)의 도움을 받아
개발했습니다.

## 라이선스

MIT
