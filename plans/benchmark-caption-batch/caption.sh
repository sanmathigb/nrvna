#!/bin/sh
# Caption every photo in img/ through llama-server. Skip photos that already have output.
mkdir -p out
for f in img/*.jpg; do
  name=$(basename "$f" .jpg)
  [ -f "out/$name.txt" ] && continue
  start=$(date +%s)
  b64=$(base64 -i "$f" | tr -d '\n')
  curl -s http://127.0.0.1:8081/v1/chat/completions \
    -H 'Content-Type: application/json' \
    -d "{\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"Describe the image in one short sentence.\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,$b64\"}}]}]}" \
    | python3 -c 'import sys,json; print(json.load(sys.stdin)["choices"][0]["message"]["content"].strip())' \
    > "out/$name.txt.tmp" && mv "out/$name.txt.tmp" "out/$name.txt"
  echo "$name $(( $(date +%s) - start ))s" >> caption.log
done
