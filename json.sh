cd /Users/alexe70/ai/folloup-sticky

grep -rln --include=CMakeLists.txt -E '\bjson\b' . | while IFS= read -r f; do
  # Пропускаем корневой CMakeLists.txt проекта — у него нет register
  if [ "$f" = "./CMakeLists.txt" ]; then
    echo "SKIP (root): $f"
    continue
  fi

  echo "=== Правлю: $f"
  cp "$f" "$f.bak"

  # Удаляем слово 'json' только в строках, не относящихся к SRCS/файлам/комментариям
  perl -i -pe 's/\bjson\b//g unless /SRCS|\.c\b|\.h\b|#/' "$f"

  dir=$(dirname "$f")

  if [ ! -f "$dir/idf_component.yml" ]; then
    printf 'dependencies:\n  espressif/cjson: "^1.7.19"\n' > "$dir/idf_component.yml"
    echo "    created  $dir/idf_component.yml"
  else
    if grep -q 'espressif/cjson' "$dir/idf_component.yml"; then
      echo "    ok: espressif/cjson уже есть в $dir/idf_component.yml"
    else
      echo "    ⚠️  ВНИМАНИЕ: $dir/idf_component.yml существует, добавьте espressif/cjson вручную"
    fi
  fi
done
