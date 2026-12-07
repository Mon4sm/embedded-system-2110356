FROM python:3.12-slim-bookworm

ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
WORKDIR /app
RUN useradd --system --no-create-home bot
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY --chmod=0644 bot.py .

USER bot
RUN test -r /app/bot.py
CMD ["python", "bot.py"]
