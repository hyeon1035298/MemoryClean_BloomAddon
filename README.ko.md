# 메모리 정리 (Bloom 애드온)

[English](README.md)

[Bloom](https://github.com/hyeon1035298/Bloom) 런처용 애드온입니다. 작업표시줄에 작은 RAM 모듈을 띄워 메모리나 CPU 사용률, 또는 둘 다를 아이콘 두 개로 보여 줍니다. 아이콘을 오른쪽 클릭하면 메모리와 CPU가 바뀌고, 클릭하면 화면 두 개짜리 창이 열립니다.

- **정리**: 지금 메모리를 비우고, 비울 영역을 고르고, 사용률이 일정 비율을 넘거나 몇 분마다 자동으로 정리합니다.
- **프로그램**: 실행 중인 프로그램을 메모리나 CPU 순으로 보여 주고 끝낼 수 있습니다. 목록과 CPU는 이 화면이 열려 있을 때만 읽습니다. Bloom의 기본 테마에서는 두 화면이 탭이고, 글래스에서는 톱니바퀴 옆 아이콘으로 목록을 엽니다.

제외 목록에 넣은 프로그램은 정리할 때 메모리를 비우지 않습니다. Bloom은 처음부터 들어 있습니다. 톱니바퀴는 설정(표시 항목과 아이콘 모양, 영역, 자동 정리, 제외, 도우미)을 엽니다.

[PillTaskbar](https://github.com/hyeon1035298/PillTaskbar_BloomAddon)의 독립형 작업표시줄에서는 아이콘이 시계 옆에 놓입니다. Windows 작업표시줄과 PillTaskbar 호환 모드에서는 시계 옆 알림 영역에 저절로 나옵니다. 숨겨진 아이콘 안으로 옮겨 두면 업데이트한 뒤에도 그대로 숨어 있습니다. PillTaskbar를 켜 두지 않아도 됩니다. 애드온은 별도 프로그램으로 실행되어 파일 탐색기에 코드를 넣지 않습니다. Bloom이 PillTaskbar의 작은 호스트 프로그램을 실행하면 호스트가 애드온을 켜고 계속 지켜봅니다.

PillTaskbar와 자동 숨김 작업표시줄을 쓰면, 작업표시줄이 들어가 있는 동안 PillTaskbar 아일랜드에도 메모리와 CPU 사용률을 이 아이콘으로 보여 줄 수 있습니다. 가운데 아일랜드, 또는 화면 왼쪽이나 오른쪽 모서리의 아일랜드 중 어디에 둘지는 PillTaskbar 아일랜드 설정에서 고릅니다.

## 필요한 것

- Windows 11, 64비트
- Bloom 2.0.0 이상

## 설치

1. [Releases](https://github.com/hyeon1035298/MemoryClean_BloomAddon/releases)에서 `MemoryClean_BloomAddon-<버전>.zip`을 받습니다.
2. `%LOCALAPPDATA%\Bloom\user-addons\memory-clean\`에 풉니다. 폴더 이름은 `memory-clean`이어야 합니다.
3. Bloom을 다시 시작하고 설정 › 애드온에서 "메모리 정리"를 켭니다.

지울 때는 도우미를 설치했다면 먼저 제거하고(톱니바퀴 › 도우미), 애드온을 끈 뒤 폴더를 지웁니다.

### 도우미 (선택)

관리자 권한 없이는 내 프로그램들의 작업 집합만 줄입니다. 대기 목록, 수정된 페이지 목록, 파일 캐시 같은 시스템 전체 목록을 비우려면 관리자 권한이 필요하고, 도우미가 그 일을 맡습니다.

- 설치할 때 관리자 권한을 한 번 묻습니다(UAC 한 번). `MemoryCleanHelper.exe`를 `%ProgramFiles%\Bloom Add-ons\MemoryClean\`에 복사하고, 애드온이 요청할 때만 높은 권한으로 실행되는 예약 작업을 `\Bloom\` 아래에 등록합니다.
- 요청 하나(이 영역 비우기, 이 프로그램 끝내기)만 하고 바로 끝납니다. 결과는 `%LOCALAPPDATA%\Bloom\addons\memory-clean\helper-result.json`에 씁니다.
- 정리는 묻지 않고 예약 작업으로 합니다. 관리자 권한으로 실행 중인 프로그램을 끝낼 때는 매번 묻습니다(끝내기 한 번에 UAC 한 번). 예약 작업은 프로그램을 끝내지 않으므로, 내 다른 프로그램이 이를 이용해 몰래 끝낼 수 없습니다.
- 제거하면(UAC 한 번 더) 예약 작업을 지우고, 다른 사용자의 작업이 남아 있지 않으면 폴더도 지웁니다.

## 설정

Bloom의 애드온 설정 화면에는 테마(`pill.theme`, Windows 작업표시줄 테마, 다크, 라이트), 유리 효과(`pill.glass`), 스타일(`pill.uiStyle`, 기본, 글래스), 새로 고침 간격(`widget.refreshSeconds`, 1~10초)이 있습니다. 테마와 유리 효과, 스타일은 Bloom이 자기 값으로 맞춥니다. 나머지(영역, 자동 정리, 제외, 아이콘 모양)는 애드온 창에서 바꾸며 `%LOCALAPPDATA%\Bloom\addons\memory-clean\prefs.json`에 저장됩니다.

## 빌드

[README.md](README.md#build-from-source)를 보세요. 이 저장소와 PillTaskbar_BloomAddon을 나란히 받고 `bash build.sh`를 실행합니다.

## 라이선스

GNU General Public License 3.0 only(`LICENSE`). 출처와 라이선스 전문은 `THIRD_PARTY.md`에 있습니다. 보증은 없습니다. 프로그램을 끝내거나 시스템 메모리 목록을 비우므로 본인 책임 아래 쓰세요. Microsoft, Mem Reduct와 관계가 없는 프로젝트입니다.
