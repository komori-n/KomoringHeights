package io.github.komori_n.komoringheights.oex;

import android.app.Activity;
import android.os.Bundle;
import android.text.util.Linkify;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.IOException;
import java.io.InputStream;
import java.util.Scanner;

/// launcher から開いたときに使い方と、GPLv3 の表示、ソースの場所を表示する。エンジンの実行は ShogiDroid2 が行う。
public final class InfoActivity extends Activity {
  @Override
  protected void onCreate(Bundle savedInstanceState) {
    super.onCreate(savedInstanceState);

    String version = "";
    try {
      version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
    } catch (Exception e) {
      // 版を出せなくても案内は出す。
    }

    TextView text = new TextView(this);
    text.setText(
        "KomoringHeights " + version + "\n\n" + getString(stringId("info")) + "\n\n"
        + getString(stringId("license"), version) + "\n\n" + licenseText());
    text.setTextSize(16);
    int padding = (int) (16 * getResources().getDisplayMetrics().density);
    text.setPadding(padding, padding, padding, padding);
    Linkify.addLinks(text, Linkify.WEB_URLS);

    ScrollView root = new ScrollView(this);
    // targetSdk 35 以降は edge-to-edge が強制されるので、system bar の分の余白を取る。
    root.setFitsSystemWindows(true);
    root.addView(text);
    setContentView(root);
  }

  private int stringId(String name) {
    return getResources().getIdentifier(name, "string", getPackageName());
  }

  private String licenseText() {
    try (InputStream input = getAssets().open("Copying.txt");
        Scanner scanner = new Scanner(input, "UTF-8").useDelimiter("\\A")) {
      return scanner.next();
    } catch (IOException e) {
      return "https://www.gnu.org/licenses/gpl-3.0.html";
    }
  }
}
