"""저장된 전투 거절 스크린숏에 시각과 고정 라벨을 찍어 result.png 로 남기는 도구입니다.

계층: 도구·테스트(단독 실행 스크립트). 현재 앱 코드에서 이 모듈을 import 하는 곳은 없고,
`python -m pi_app.rejection_image` 처럼 직접 실행해 쓰는 것으로 보인다.
입력은 decision.save_rejection_reason 이 덮어쓰는 `pi/logs/14/reason.png` 이고, Pillow 로 글자를 그린 뒤
같은 폴더의 result.png 를 원자적으로 교체한다.
"""
from datetime import datetime
from pathlib import Path
from tempfile import NamedTemporaryFile


# DEFAULT_SOURCE 는 전투 거절 14 를 받았을 때 앱이 저장하는 원본 PNG 경로입니다.
# decision.py 의 log_dir/'14'/'reason.png' 와 같은 파일을 가리켜야 인자 없이 실행해도 최신 사진을 처리합니다.
DEFAULT_SOURCE = Path(__file__).resolve().parents[1] / 'logs' / '14' / 'reason.png'
# FONT_PATH 는 한글을 그릴 수 있는 Pi(Debian) 의 나눔고딕 경로입니다.
# 기본 비트맵 글꼴은 한글·크기 지정이 안 되므로 우선 시도하고, 없으면 load_default 로 물러납니다.
FONT_PATH = '/usr/share/fonts/truetype/nanum/NanumGothic.ttf'
# FONT_SIZE 는 찍을 글자 크기(픽셀)입니다.
# 1280×720 이상 스크린숏에서 확대 없이 읽힐 만한 크기로 고른 값으로 보입니다.
FONT_SIZE = 24
# LABEL 은 이미지 중앙 부근에 찍는 고정 표식 문자열입니다.
# 어떤 기기·사람이 처리한 사진인지 표시하려는 용도로 보이며, 코드에서는 의미를 해석하지 않습니다.
LABEL = 'BAEGG'


def annotate_reason(source=DEFAULT_SOURCE):
    """annotate_reason 은 원본 PNG 에 현재 시각과 LABEL 을 그려 result.png 로 저장하고 그 경로를 반환합니다.

    임시 파일에 먼저 쓰고 replace 로 바꿔, 다른 프로세스가 반쯤 쓴 result.png 를 읽지 않게 합니다.
    좌표는 이미지 픽셀 기준: 시각은 (10,10) 초록, LABEL 은 (500,250) 빨강.
    """
    # Pillow 는 이 도구에서만 필요하므로 import 를 함수 안에 두어 앱 기동 의존성을 늘리지 않는다.
    from PIL import Image, ImageDraw, ImageFont

    try:
        font = ImageFont.truetype(FONT_PATH, FONT_SIZE)
    except OSError:
        # 글꼴 파일이 없는 환경에서도 결과물은 만들 수 있게 기본 글꼴로 물러난다(한글은 깨질 수 있다).
        font = ImageFont.load_default()

    # with 블록을 벗어나면 원본 파일 핸들이 닫히므로, convert 로 메모리 사본을 만들어 둔다.
    with Image.open(source) as original:
        image = original.convert('RGB')
    draw = ImageDraw.Draw(image)
    timestamp = datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    draw.text((10, 10), timestamp, font=font, fill=(0, 255, 0))
    draw.text((500, 250), LABEL, font=font, fill=(255, 0, 0))

    output = source.with_name('result.png')
    # 같은 디렉터리에 임시 파일을 만들어야 replace 가 같은 파일시스템 안의 원자적 rename 이 된다.
    with NamedTemporaryFile(dir=output.parent, prefix='.result_', suffix='.tmp', delete=False) as file:
        temporary = Path(file.name)
    try:
        image.save(temporary, format='PNG')
        temporary.replace(output)
    finally:
        # 성공했으면 이미 rename 되어 없고, 실패했으면 남은 임시 파일을 지운다.
        temporary.unlink(missing_ok=True)
    return output


if __name__ == '__main__':
    print(f'저장 완료: {annotate_reason()}')
