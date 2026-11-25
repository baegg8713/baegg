"""Add a timestamp and a fixed label to the saved rejection screenshot."""
from datetime import datetime
from pathlib import Path
from tempfile import NamedTemporaryFile


DEFAULT_SOURCE = Path(__file__).resolve().parents[1] / 'logs' / '14' / 'reason.png'
FONT_PATH = '/usr/share/fonts/truetype/nanum/NanumGothic.ttf'
FONT_SIZE = 24
LABEL = 'BAEGG'


def annotate_reason(source=DEFAULT_SOURCE):
    from PIL import Image, ImageDraw, ImageFont

    try:
        font = ImageFont.truetype(FONT_PATH, FONT_SIZE)
    except OSError:
        font = ImageFont.load_default()

    with Image.open(source) as original:
        image = original.convert('RGB')
    draw = ImageDraw.Draw(image)
    timestamp = datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    draw.text((10, 10), timestamp, font=font, fill=(0, 255, 0))
    draw.text((500, 250), LABEL, font=font, fill=(255, 0, 0))

    output = source.with_name('result.png')
    with NamedTemporaryFile(dir=output.parent, prefix='.result_', suffix='.tmp', delete=False) as file:
        temporary = Path(file.name)
    try:
        image.save(temporary, format='PNG')
        temporary.replace(output)
    finally:
        temporary.unlink(missing_ok=True)
    return output


if __name__ == '__main__':
    print(f'저장 완료: {annotate_reason()}')
