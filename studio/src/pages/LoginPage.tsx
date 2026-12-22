import { useState, type FormEvent } from 'react'
import { Eye, KeyRound, ShieldCheck } from 'lucide-react'
import { toast } from 'sonner'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { useAuth } from '@/lib/auth-context'

export function LoginPage() {
  const { login, loginWithApiKey } = useAuth()
  const [username, setUsername] = useState('admin')
  const [password, setPassword] = useState('')
  const [apiKey, setApiKey] = useState('')
  const [submitting, setSubmitting] = useState(false)

  const handlePasswordSubmit = async (e: FormEvent) => {
    e.preventDefault()
    setSubmitting(true)
    try {
      await login(username, password)
      toast.success('已登录 VisionFlow Studio')
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '登录失败')
    } finally {
      setSubmitting(false)
    }
  }

  const handleKeySubmit = async (e: FormEvent) => {
    e.preventDefault()
    if (!apiKey.trim()) return
    setSubmitting(true)
    try {
      await loginWithApiKey(apiKey)
      toast.success('已使用 API Key 连接')
    } catch (err) {
      toast.error(err instanceof Error ? err.message : 'API Key 无效或已吊销')
    } finally {
      setSubmitting(false)
    }
  }

  return (
    <div className="min-h-screen flex items-center justify-center bg-muted/40 p-4">
      <Card className="w-full max-w-md shadow-sm">
        <CardHeader className="space-y-3 text-center">
          <div className="mx-auto flex h-11 w-11 items-center justify-center rounded-xl bg-foreground text-background">
            <Eye className="h-5 w-5" />
          </div>
          <div>
            <CardTitle className="text-xl tracking-tight">VisionFlow Studio</CardTitle>
            <CardDescription className="mt-1">
              C++20 机器视觉与深度学习算法编排平台
            </CardDescription>
          </div>
        </CardHeader>
        <CardContent>
          <Tabs defaultValue="password" className="w-full">
            <TabsList className="grid w-full grid-cols-2 mb-4">
              <TabsTrigger value="password" className="gap-1.5">
                <ShieldCheck className="h-3.5 w-3.5" />
                账号登录
              </TabsTrigger>
              <TabsTrigger value="apikey" className="gap-1.5">
                <KeyRound className="h-3.5 w-3.5" />
                API Key
              </TabsTrigger>
            </TabsList>

            <TabsContent value="password">
              <form onSubmit={handlePasswordSubmit} className="space-y-4">
                <div className="space-y-2">
                  <Label htmlFor="username">用户名</Label>
                  <Input
                    id="username"
                    value={username}
                    onChange={(e) => setUsername(e.target.value)}
                    autoComplete="username"
                    required
                  />
                </div>
                <div className="space-y-2">
                  <Label htmlFor="password">密码</Label>
                  <Input
                    id="password"
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    autoComplete="current-password"
                    placeholder="输入管理员密码"
                    required
                  />
                </div>
                <Button type="submit" className="w-full" disabled={submitting}>
                  {submitting ? '正在验证...' : '登录'}
                </Button>
              </form>
            </TabsContent>

            <TabsContent value="apikey">
              <form onSubmit={handleKeySubmit} className="space-y-4">
                <div className="space-y-2">
                  <Label htmlFor="apikey">前缀化 API Key</Label>
                  <Input
                    id="apikey"
                    type="password"
                    value={apiKey}
                    onChange={(e) => setApiKey(e.target.value)}
                    placeholder="vis_sk_..."
                    required
                  />
                </div>
                <p className="text-xs text-muted-foreground">
                  仅保存在当前标签页内存中，遵循最小权限 Scopes 校验。
                </p>
                <Button type="submit" className="w-full" disabled={submitting}>
                  {submitting ? '正在连接...' : '使用 Key 登录'}
                </Button>
              </form>
            </TabsContent>
          </Tabs>
        </CardContent>
      </Card>
    </div>
  )
}
